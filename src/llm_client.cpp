#include "netbench/llm_client.hpp"

#include <curl/curl.h>

#include <cctype>
#include <chrono>
#include <string>

#include <nlohmann/json.hpp>

#include "netbench/wire_capture.hpp"

// How this file works (top to bottom):
//   1. Provider info helpers (names, env vars, default models, hostnames)
//   2. Request builders (URL, JSON body, auth headers)
//   3. Response parsers (one for normal JSON, one for streaming SSE events)
//   4. libcurl callbacks (collect HTTP body bytes and response headers)
//   5. run_request(): ties everything together in one easy-to-follow flow

namespace netbench {

using json = nlohmann::json;

namespace {

// --- Small string & unit helpers ---

std::string to_lower(std::string text) {
    for (size_t i = 0; i < text.size(); ++i) {
        unsigned char ch = static_cast<unsigned char>(text[i]);
        text[i] = static_cast<char>(std::tolower(ch));
    }
    return text;
}

std::string trim_whitespace(std::string text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.erase(0, 1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                             text.back() == '\r' || text.back() == '\n')) {
        text.pop_back();
    }
    return text;
}

double microseconds_to_ms(curl_off_t us) {
    return static_cast<double>(us) / 1000.0;
}

std::string http_version_string(long version) {
    if (version == CURL_HTTP_VERSION_1_0) return "HTTP/1.0";
    if (version == CURL_HTTP_VERSION_1_1) return "HTTP/1.1";
    if (version == CURL_HTTP_VERSION_2_0) return "HTTP/2";
#ifdef CURL_HTTP_VERSION_3
    if (version == CURL_HTTP_VERSION_3) return "HTTP/3";
#endif
    return "unknown";
}

// --- Request builders ---

std::string build_url(Provider provider, const std::string& model, bool stream) {
    if (provider == Provider::OpenAI) {
        return "https://api.openai.com/v1/chat/completions";
    }
    if (provider == Provider::Gemini) {
        std::string action = stream ? ":streamGenerateContent?alt=sse" : ":generateContent";
        return "https://generativelanguage.googleapis.com/v1beta/models/" + model + action;
    }
    // Claude
    return "https://api.anthropic.com/v1/messages";
}

json build_request_json(const RequestConfig& config, const std::string& model) {
    if (config.provider == Provider::OpenAI) {
        json body = {
            {"model", model},
            {"messages", {{{"role", "user"}, {"content", config.prompt}}}},
            {"max_tokens", config.max_tokens},
            {"stream", config.stream},
        };
        if (config.stream) {
            body["stream_options"] = {{"include_usage", true}};
        }
        return body;
    }

    if (config.provider == Provider::Gemini) {
        return {
            {"contents",
             {{{"role", "user"}, {"parts", {{{"text", config.prompt}}}}}}},
            {"generationConfig", {{"maxOutputTokens", config.max_tokens}}},
        };
    }

    // Claude
    return {
        {"model", model},
        {"max_tokens", config.max_tokens},
        {"messages", {{{"role", "user"}, {"content", config.prompt}}}},
        {"stream", config.stream},
    };
}

curl_slist* build_headers(Provider provider, const std::string& api_key) {
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");

    if (provider == Provider::OpenAI) {
        std::string auth = "Authorization: Bearer " + api_key;
        headers = curl_slist_append(headers, auth.c_str());
    } else if (provider == Provider::Gemini) {
        std::string auth = "x-goog-api-key: " + api_key;
        headers = curl_slist_append(headers, auth.c_str());
    } else {
        std::string auth = "x-api-key: " + api_key;
        headers = curl_slist_append(headers, auth.c_str());
        headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
    }

    return headers;
}

// --- State collected during a libcurl HTTP call ---

struct ResponseState {
    Provider provider = Provider::OpenAI;
    bool stream = false;
    std::string raw_body;         // full response body (after decompression)
    std::string line_buffer;      // incomplete SSE line waiting for '\n'
    std::string text;             // combined reply text (when streaming)
    TokenUsage usage;             // token counts (when streaming)
    uint64_t sse_chunks = 0;
    std::string content_encoding; // e.g., "gzip", "br", or empty

    std::chrono::steady_clock::time_point start_time;
    bool saw_first_token = false;
    double ttft_ms = 0.0;
};

void record_first_token(ResponseState& state) {
    if (state.saw_first_token) {
        return;
    }
    state.saw_first_token = true;
    auto elapsed = std::chrono::steady_clock::now() - state.start_time;
    state.ttft_ms = std::chrono::duration<double, std::milli>(elapsed).count();
}

// --- Response parsers ---

void read_openai_usage(const json& usage_json, TokenUsage& usage) {
    usage.has_usage = true;
    usage.input_tokens = usage_json.value("prompt_tokens", usage.input_tokens);
    usage.output_tokens = usage_json.value("completion_tokens", usage.output_tokens);
    usage.total_tokens = usage_json.value("total_tokens", usage.total_tokens);
    if (usage_json.contains("prompt_tokens_details") &&
        usage_json["prompt_tokens_details"].is_object()) {
        usage.cached_tokens =
            usage_json["prompt_tokens_details"].value("cached_tokens", usage.cached_tokens);
    }
}

void read_gemini_usage(const json& usage_json, TokenUsage& usage) {
    usage.has_usage = true;
    usage.input_tokens = usage_json.value("promptTokenCount", usage.input_tokens);
    usage.output_tokens = usage_json.value("candidatesTokenCount", usage.output_tokens);
    usage.total_tokens = usage_json.value("totalTokenCount", usage.total_tokens);
    usage.cached_tokens = usage_json.value("cachedContentTokenCount", usage.cached_tokens);
}

// Parses one JSON payload from a streaming "data: {...}" line.
void parse_stream_event(ResponseState& state, const std::string& payload) {
    if (payload.empty() || payload == "[DONE]") {
        return;
    }

    // parse(..., false) returns a "discarded" object instead of throwing an exception.
    json doc = json::parse(payload, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return;
    }

    state.sse_chunks++;

    if (state.provider == Provider::OpenAI) {
        if (doc.contains("choices") && doc["choices"].is_array() && !doc["choices"].empty()) {
            json delta = doc["choices"][0].value("delta", json::object());
            if (delta.contains("content") && delta["content"].is_string()) {
                std::string piece = delta["content"].get<std::string>();
                if (!piece.empty()) {
                    record_first_token(state);
                    state.text += piece;
                }
            }
        }
        if (doc.contains("usage") && doc["usage"].is_object()) {
            read_openai_usage(doc["usage"], state.usage);
        }
    } else if (state.provider == Provider::Gemini) {
        if (doc.contains("candidates") && doc["candidates"].is_array() &&
            !doc["candidates"].empty()) {
            json content = doc["candidates"][0].value("content", json::object());
            if (content.contains("parts") && content["parts"].is_array()) {
                for (const json& part : content["parts"]) {
                    if (part.contains("text") && part["text"].is_string()) {
                        std::string piece = part["text"].get<std::string>();
                        if (!piece.empty()) {
                            record_first_token(state);
                            state.text += piece;
                        }
                    }
                }
            }
        }
        if (doc.contains("usageMetadata") && doc["usageMetadata"].is_object()) {
            read_gemini_usage(doc["usageMetadata"], state.usage);
        }
    } else {
        // Claude SSE events have a "type" field.
        std::string type = doc.value("type", "");
        if (type == "message_start" && doc.contains("message") && doc["message"].is_object()) {
            json message = doc["message"];
            if (message.contains("usage") && message["usage"].is_object()) {
                json u = message["usage"];
                state.usage.has_usage = true;
                state.usage.input_tokens = u.value("input_tokens", state.usage.input_tokens);
                state.usage.cached_tokens =
                    u.value("cache_read_input_tokens", state.usage.cached_tokens);
            }
        } else if (type == "content_block_delta" && doc.contains("delta") &&
                   doc["delta"].is_object()) {
            json delta = doc["delta"];
            if (delta.value("type", "") == "text_delta" && delta.contains("text") &&
                delta["text"].is_string()) {
                std::string piece = delta["text"].get<std::string>();
                if (!piece.empty()) {
                    record_first_token(state);
                    state.text += piece;
                }
            }
        } else if (type == "message_delta" && doc.contains("usage") && doc["usage"].is_object()) {
            state.usage.has_usage = true;
            state.usage.output_tokens =
                doc["usage"].value("output_tokens", state.usage.output_tokens);
            state.usage.total_tokens = state.usage.input_tokens + state.usage.output_tokens;
        }
    }
}

void parse_sse_line(ResponseState& state, const std::string& line) {
    if (line.rfind("data:", 0) != 0) {
        return;  // ignore comments, "event:", and blank lines
    }
    std::string payload = trim_whitespace(line.substr(5));
    parse_stream_event(state, payload);
}

// Parses a normal (non-streaming) JSON response body.
void parse_reply_json(Provider provider, const std::string& body, BenchmarkResult& result) {
    json doc = json::parse(body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        result.error = "Failed to parse JSON response";
        return;
    }

    if (provider == Provider::OpenAI) {
        if (doc.contains("choices") && doc["choices"].is_array() && !doc["choices"].empty()) {
            json message = doc["choices"][0].value("message", json::object());
            if (message.contains("content") && message["content"].is_string()) {
                result.response_text = message["content"].get<std::string>();
            }
        }
        if (doc.contains("usage") && doc["usage"].is_object()) {
            read_openai_usage(doc["usage"], result.tokens);
        }
    } else if (provider == Provider::Gemini) {
        if (doc.contains("candidates") && doc["candidates"].is_array() &&
            !doc["candidates"].empty()) {
            json content = doc["candidates"][0].value("content", json::object());
            if (content.contains("parts") && content["parts"].is_array()) {
                for (const json& part : content["parts"]) {
                    if (part.contains("text") && part["text"].is_string()) {
                        result.response_text += part["text"].get<std::string>();
                    }
                }
            }
        }
        if (doc.contains("usageMetadata") && doc["usageMetadata"].is_object()) {
            read_gemini_usage(doc["usageMetadata"], result.tokens);
        }
    } else {
        // Claude
        if (doc.contains("content") && doc["content"].is_array()) {
            for (const json& block : doc["content"]) {
                if (block.value("type", "") == "text" && block.contains("text") &&
                    block["text"].is_string()) {
                    result.response_text += block["text"].get<std::string>();
                }
            }
        }
        if (doc.contains("usage") && doc["usage"].is_object()) {
            json u = doc["usage"];
            result.tokens.has_usage = true;
            result.tokens.input_tokens = u.value("input_tokens", 0LL);
            result.tokens.output_tokens = u.value("output_tokens", 0LL);
            result.tokens.cached_tokens = u.value("cache_read_input_tokens", 0LL);
            result.tokens.total_tokens = result.tokens.input_tokens + result.tokens.output_tokens;
        }
    }
}

// --- libcurl callbacks (called as HTTP data arrives) ---

size_t on_body_bytes(char* data, size_t size, size_t count, void* user_data) {
    size_t total_bytes = size * count;
    ResponseState* state = static_cast<ResponseState*>(user_data);

    state->raw_body.append(data, total_bytes);

    if (state->stream) {
        state->line_buffer.append(data, total_bytes);
        size_t newline = state->line_buffer.find('\n');
        while (newline != std::string::npos) {
            std::string line = trim_whitespace(state->line_buffer.substr(0, newline));
            state->line_buffer.erase(0, newline + 1);
            parse_sse_line(*state, line);
            newline = state->line_buffer.find('\n');
        }
    }

    return total_bytes;
}

size_t on_header_line(char* data, size_t size, size_t count, void* user_data) {
    size_t total_bytes = size * count;
    ResponseState* state = static_cast<ResponseState*>(user_data);

    std::string line(data, total_bytes);
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
        std::string header_name = to_lower(line.substr(0, colon));
        if (header_name == "content-encoding") {
            state->content_encoding = trim_whitespace(line.substr(colon + 1));
        }
    }

    return total_bytes;
}

void collect_curl_metrics(CURL* curl, const ResponseState& state, HttpMetrics& http) {
    long status = 0;
    long version = 0;
    long header_size = 0;
    curl_off_t upload = 0;
    curl_off_t download = 0;
    curl_off_t dns_us = 0;
    curl_off_t connect_us = 0;
    curl_off_t tls_us = 0;
    curl_off_t first_byte_us = 0;
    curl_off_t total_us = 0;

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(curl, CURLINFO_HTTP_VERSION, &version);
    curl_easy_getinfo(curl, CURLINFO_HEADER_SIZE, &header_size);
    curl_easy_getinfo(curl, CURLINFO_SIZE_UPLOAD_T, &upload);
    curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &download);
    curl_easy_getinfo(curl, CURLINFO_NAMELOOKUP_TIME_T, &dns_us);
    curl_easy_getinfo(curl, CURLINFO_CONNECT_TIME_T, &connect_us);
    curl_easy_getinfo(curl, CURLINFO_APPCONNECT_TIME_T, &tls_us);
    curl_easy_getinfo(curl, CURLINFO_STARTTRANSFER_TIME_T, &first_byte_us);
    curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME_T, &total_us);

    http.http_status = status;
    http.http_version = http_version_string(version);
    http.content_encoding = state.content_encoding.empty() ? "identity" : state.content_encoding;
    http.header_bytes_rx = header_size;
    http.upload_bytes = static_cast<long long>(upload);
    http.download_bytes = static_cast<long long>(download);
    http.body_bytes_rx = static_cast<long long>(state.raw_body.size());
    http.dns_ms = microseconds_to_ms(dns_us);
    http.connect_ms = microseconds_to_ms(connect_us);
    http.tls_ms = microseconds_to_ms(tls_us);
    http.total_ms = microseconds_to_ms(total_us);
    http.ttft_ms = state.saw_first_token ? state.ttft_ms : microseconds_to_ms(first_byte_us);
    http.sse_chunks = state.sse_chunks;
}

}  // namespace

// --- Provider metadata helpers ---

std::string provider_name(Provider provider) {
    if (provider == Provider::OpenAI) return "openai";
    if (provider == Provider::Gemini) return "gemini";
    return "claude";
}

std::string provider_api_key_env(Provider provider) {
    if (provider == Provider::OpenAI) return "OPENAI_API_KEY";
    if (provider == Provider::Gemini) return "GEMINI_API_KEY";
    return "ANTHROPIC_API_KEY";
}

std::string provider_model_env(Provider provider) {
    if (provider == Provider::OpenAI) return "OPENAI_MODEL";
    if (provider == Provider::Gemini) return "GEMINI_MODEL";
    return "ANTHROPIC_MODEL";
}

std::string provider_default_model(Provider provider) {
    if (provider == Provider::OpenAI) return "gpt-4o-mini";
    if (provider == Provider::Gemini) return "gemini-3.5-flash-lite";
    return "claude-sonnet-4-20250514";
}

std::string provider_host(Provider provider) {
    if (provider == Provider::OpenAI) return "api.openai.com";
    if (provider == Provider::Gemini) return "generativelanguage.googleapis.com";
    return "api.anthropic.com";
}

bool parse_provider(const std::string& name, Provider& out) {
    std::string lower = to_lower(name);
    if (lower == "openai" || lower == "gpt") {
        out = Provider::OpenAI;
        return true;
    }
    if (lower == "gemini" || lower == "google") {
        out = Provider::Gemini;
        return true;
    }
    if (lower == "claude" || lower == "anthropic") {
        out = Provider::Claude;
        return true;
    }
    return false;
}

// --- Main request entry point ---

BenchmarkResult run_request(const RequestConfig& config) {
    BenchmarkResult result;
    result.provider = config.provider;
    result.model = config.model.empty() ? provider_default_model(config.provider) : config.model;
    result.endpoint = build_url(config.provider, result.model, config.stream);
    result.stream = config.stream;
    result.accept_encoding = config.accept_encoding.empty() ? "auto" : config.accept_encoding;

    if (config.api_key.empty()) {
        result.error = "Missing API key (set " + provider_api_key_env(config.provider) + ")";
        return result;
    }

    // 1. Resolve the server IP once so libcurl and PcapPlusPlus use the exact same IP.
    std::string host = provider_host(config.provider);
    std::string peer_ip = resolve_ipv4(host);

    // 2. Create the libcurl request object and headers.
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        result.error = "curl_easy_init() failed";
        return result;
    }

    curl_slist* headers = build_headers(config.provider, config.api_key);
    curl_slist* resolve_list = nullptr;
    if (!peer_ip.empty()) {
        std::string pin = host + ":443:" + peer_ip;
        resolve_list = curl_slist_append(resolve_list, pin.c_str());
        curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve_list);
    }

    // 3. Configure the HTTPS POST request.
    std::string request_body = build_request_json(config, result.model).dump();

    ResponseState state;
    state.provider = config.provider;
    state.stream = config.stream;

    curl_easy_setopt(curl, CURLOPT_URL, result.endpoint.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request_body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                     static_cast<curl_off_t>(request_body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body_bytes);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &state);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, on_header_line);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &state);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, config.accept_encoding.c_str());
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);

    // 4. Start packet capture, send the request, then stop packet capture.
    WireCapture capture;
    if (config.capture_packets) {
        capture.start(peer_ip, 443, config.capture_interface);
    }

    state.start_time = std::chrono::steady_clock::now();
    CURLcode curl_status = curl_easy_perform(curl);

    if (config.capture_packets) {
        result.wire = capture.stop();
    }

    // 5. Collect HTTP stats and parse the API reply.
    collect_curl_metrics(curl, state, result.http);

    if (curl_status != CURLE_OK) {
        result.error = std::string("curl error: ") + curl_easy_strerror(curl_status);
    } else if (result.http.http_status < 200 || result.http.http_status >= 300) {
        result.error = "HTTP " + std::to_string(result.http.http_status) + ": " +
                       state.raw_body.substr(0, 300);
    } else if (config.stream) {
        if (!state.line_buffer.empty()) {
            parse_sse_line(state, trim_whitespace(state.line_buffer));
        }
        result.response_text = state.text;
        result.tokens = state.usage;
        result.http.sse_chunks = state.sse_chunks;
    } else {
        parse_reply_json(config.provider, state.raw_body, result);
    }

    // 6. Free C resources created by libcurl.
    curl_slist_free_all(resolve_list);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return result;
}

}  // namespace netbench
