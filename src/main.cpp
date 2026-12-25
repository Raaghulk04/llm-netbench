#include <curl/curl.h>

#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "netbench/llm_client.hpp"
#include "netbench/types.hpp"

// Entry point for the llm-netbench CLI.
// Parses command-line flags, runs the requested providers one by one,
// prints a comparison table, and optionally saves results to a JSON file.

namespace {

using json = nlohmann::json;

std::string get_env(const std::string& name) {
    const char* value = std::getenv(name.c_str());
    if (value == nullptr) {
        return "";
    }
    return std::string(value);
}

void print_usage(const char* program_name) {
    std::cout << "Usage: " << program_name << " [options]\n\n"
              << "Options:\n"
              << "  --provider <name>    openai | gemini | claude (repeatable)\n"
              << "  --all                Run all providers that have an API key env var set\n"
              << "  --model <name>       Override model (when one provider is selected)\n"
              << "  --prompt <text>      Prompt to send\n"
              << "  --stream             Enable SSE streaming\n"
              << "  --no-stream          Disable streaming (default)\n"
              << "  --encoding <val>     auto | identity | gzip (default: auto)\n"
              << "  --max-tokens <n>     Max output tokens (default: 256)\n"
              << "  --iface <name>       Network interface for capture (default: auto)\n"
              << "  --no-capture         Skip PcapPlusPlus packet capture\n"
              << "  --json <path>        Save benchmark results as JSON\n"
              << "  --show-response      Print each model's reply text\n"
              << "  -h, --help           Show this help message\n\n"
              << "API key environment variables:\n"
              << "  OpenAI: OPENAI_API_KEY    (model override: OPENAI_MODEL)\n"
              << "  Gemini: GEMINI_API_KEY    (model override: GEMINI_MODEL)\n"
              << "  Claude: ANTHROPIC_API_KEY (model override: ANTHROPIC_MODEL)\n";
}

std::string format_kb(double bytes) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << (bytes / 1024.0);
    return out.str();
}

std::string format_ms(double ms) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(0) << ms;
    return out.str();
}

std::string format_bytes_per_token(uint64_t bytes, long long tokens) {
    if (tokens <= 0) {
        return "-";
    }
    std::ostringstream out;
    out << std::fixed << std::setprecision(1)
        << (static_cast<double>(bytes) / static_cast<double>(tokens));
    return out.str();
}

json to_json(const netbench::BenchmarkResult& r) {
    return {
        {"provider", netbench::provider_name(r.provider)},
        {"model", r.model},
        {"endpoint", r.endpoint},
        {"stream", r.stream},
        {"accept_encoding", r.accept_encoding},
        {"http",
         {
             {"status", r.http.http_status},
             {"version", r.http.http_version},
             {"content_encoding", r.http.content_encoding},
             {"upload_bytes", r.http.upload_bytes},
             {"download_bytes", r.http.download_bytes},
             {"header_bytes_rx", r.http.header_bytes_rx},
             {"body_bytes_rx_decoded", r.http.body_bytes_rx},
             {"dns_ms", r.http.dns_ms},
             {"connect_ms", r.http.connect_ms},
             {"tls_ms", r.http.tls_ms},
             {"ttft_ms", r.http.ttft_ms},
             {"total_ms", r.http.total_ms},
             {"sse_chunks", r.http.sse_chunks},
         }},
        {"tokens",
         {
             {"has_usage", r.tokens.has_usage},
             {"input_tokens", r.tokens.input_tokens},
             {"output_tokens", r.tokens.output_tokens},
             {"total_tokens", r.tokens.total_tokens},
             {"cached_tokens", r.tokens.cached_tokens},
         }},
        {"wire",
         {
             {"captured", r.wire.captured},
             {"interface", r.wire.interface_name},
             {"peer_ip", r.wire.peer_ip},
             {"packets_tx", r.wire.packets_tx},
             {"packets_rx", r.wire.packets_rx},
             {"bytes_tx", r.wire.bytes_tx},
             {"bytes_rx", r.wire.bytes_rx},
             {"total_bytes", r.wire.total_bytes()},
             {"error", r.wire.error},
         }},
        {"response_text", r.response_text},
        {"error", r.error},
    };
}

void print_comparison_table(const std::vector<netbench::BenchmarkResult>& results) {
    std::cout << "\n"
              << std::left << std::setw(8) << "Provider" << " "
              << std::setw(24) << "Model" << " "
              << std::setw(6) << "Mode" << " "
              << std::right << std::setw(9) << "Wire KB" << " "
              << std::setw(9) << "HTTP KB" << " "
              << std::setw(8) << "Enc" << " "
              << std::setw(7) << "InTok" << " "
              << std::setw(7) << "OutTok" << " "
              << std::setw(8) << "WireB/T" << " "
              << std::setw(8) << "TTFTms" << " "
              << std::setw(8) << "Totalms" << "\n";
    std::cout << std::string(114, '-') << "\n";

    for (const netbench::BenchmarkResult& r : results) {
        std::string mode = r.stream ? "stream" : "unary";
        std::string wire_kb =
            r.wire.captured ? format_kb(static_cast<double>(r.wire.total_bytes())) : "n/a";
        double http_total = static_cast<double>(
            r.http.upload_bytes + r.http.download_bytes + r.http.header_bytes_rx);
        std::string wire_b_per_tok =
            r.wire.captured ? format_bytes_per_token(r.wire.total_bytes(), r.tokens.output_tokens)
                            : "n/a";
        std::string in_tok = r.tokens.has_usage ? std::to_string(r.tokens.input_tokens) : "-";
        std::string out_tok = r.tokens.has_usage ? std::to_string(r.tokens.output_tokens) : "-";

        std::cout << std::left << std::setw(8) << netbench::provider_name(r.provider) << " "
                  << std::setw(24) << r.model.substr(0, 24) << " "
                  << std::setw(6) << mode << " "
                  << std::right << std::setw(9) << wire_kb << " "
                  << std::setw(9) << format_kb(http_total) << " "
                  << std::setw(8) << r.http.content_encoding.substr(0, 8) << " "
                  << std::setw(7) << in_tok << " "
                  << std::setw(7) << out_tok << " "
                  << std::setw(8) << wire_b_per_tok << " "
                  << std::setw(8) << format_ms(r.http.ttft_ms) << " "
                  << std::setw(8) << format_ms(r.http.total_ms) << "\n";
    }
    std::cout << "\n";
}

bool save_results_json(const std::string& path,
                       const std::vector<netbench::BenchmarkResult>& results) {
    json output = json::array();
    for (const netbench::BenchmarkResult& r : results) {
        output.push_back(to_json(r));
    }

    std::ofstream file(path);
    if (!file) {
        std::cerr << "Failed to write JSON output to " << path << "\n";
        return false;
    }

    file << output.dump(2) << '\n';
    std::cout << "Saved JSON results to " << path << "\n";
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<netbench::Provider> providers;
    bool run_all = false;
    std::string model_override;
    std::string prompt = "Explain TCP three-way handshake in two sentences.";
    bool stream = false;
    std::string encoding;  // empty = auto (let libcurl pick gzip/br/etc.)
    int max_tokens = 256;
    std::string iface;
    bool capture_packets = true;
    std::string json_path;
    bool show_response = false;

    // Step 1: Parse command-line arguments.
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];

        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--provider" && i + 1 < argc) {
            netbench::Provider parsed = netbench::Provider::OpenAI;
            if (!netbench::parse_provider(argv[++i], parsed)) {
                std::cerr << "Unknown provider (expected openai, gemini, or claude)\n";
                return 1;
            }
            providers.push_back(parsed);
        } else if (arg == "--all") {
            run_all = true;
        } else if (arg == "--model" && i + 1 < argc) {
            model_override = argv[++i];
        } else if (arg == "--prompt" && i + 1 < argc) {
            prompt = argv[++i];
        } else if (arg == "--stream") {
            stream = true;
        } else if (arg == "--no-stream") {
            stream = false;
        } else if (arg == "--encoding" && i + 1 < argc) {
            std::string value = argv[++i];
            encoding = (value == "auto") ? "" : value;
        } else if (arg == "--max-tokens" && i + 1 < argc) {
            max_tokens = std::stoi(argv[++i]);
        } else if (arg == "--iface" && i + 1 < argc) {
            iface = argv[++i];
        } else if (arg == "--no-capture") {
            capture_packets = false;
        } else if (arg == "--json" && i + 1 < argc) {
            json_path = argv[++i];
        } else if (arg == "--show-response") {
            show_response = true;
        } else {
            std::cerr << "Unknown or incomplete option: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    // Step 2: If no provider was passed (or --all was used), pick every provider with a key set.
    if (run_all || providers.empty()) {
        std::vector<netbench::Provider> all_providers = {
            netbench::Provider::OpenAI,
            netbench::Provider::Gemini,
            netbench::Provider::Claude,
        };
        for (netbench::Provider p : all_providers) {
            if (!get_env(netbench::provider_api_key_env(p)).empty()) {
                providers.push_back(p);
            }
        }
        if (providers.empty()) {
            std::cerr << "No API keys found in environment.\n"
                      << "Export OPENAI_API_KEY, GEMINI_API_KEY, or ANTHROPIC_API_KEY,\n"
                      << "or pass --provider <openai|gemini|claude>.\n";
            return 1;
        }
    }

    if (!model_override.empty() && providers.size() > 1) {
        std::cerr << "Note: --model applies only when one provider is selected; "
                  << "using per-provider defaults/env vars instead.\n";
        model_override.clear();
    }

    // Step 3: Initialize libcurl once and run each provider.
    curl_global_init(CURL_GLOBAL_DEFAULT);

    std::vector<netbench::BenchmarkResult> results;
    for (netbench::Provider p : providers) {
        netbench::RequestConfig config;
        config.provider = p;
        config.prompt = prompt;
        config.api_key = get_env(netbench::provider_api_key_env(p));
        config.model = !model_override.empty() ? model_override
                                               : get_env(netbench::provider_model_env(p));
        config.stream = stream;
        config.accept_encoding = encoding;
        config.max_tokens = max_tokens;
        config.capture_packets = capture_packets;
        config.capture_interface = iface;

        std::string shown_model =
            config.model.empty() ? netbench::provider_default_model(p) : config.model;
        std::cout << "Running " << netbench::provider_name(p) << " (" << shown_model << ", "
                  << (config.stream ? "stream" : "unary") << ")..." << std::flush;

        netbench::BenchmarkResult result = netbench::run_request(config);
        if (!result.error.empty()) {
            std::cout << " ERROR: " << result.error << "\n";
        } else {
            std::cout << " done (" << result.http.http_version << ")\n";
        }

        if (capture_packets && !result.wire.captured && !result.wire.error.empty()) {
            std::cout << "  [capture note] " << result.wire.error << "\n";
        }
        if (show_response && !result.response_text.empty()) {
            std::cout << "  [response] " << result.response_text << "\n";
        }

        results.push_back(result);
    }

    // Step 4: Print comparison table and optionally save JSON.
    print_comparison_table(results);

    int exit_code = 0;
    if (!json_path.empty() && !save_results_json(json_path, results)) {
        exit_code = 1;
    }

    curl_global_cleanup();
    return exit_code;
}
