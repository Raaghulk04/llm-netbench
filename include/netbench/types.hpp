#pragma once

#include <cstdint>
#include <string>

// This file defines the shared data structures ("POJOs" in Java) used across
// llm-netbench. Read this file first to see what each benchmark run records.

namespace netbench {

// Which LLM API we are calling.
enum class Provider {
    OpenAI,
    Gemini,
    Claude,
};

// Small helper functions that return metadata for each provider.
std::string provider_name(Provider provider);
std::string provider_api_key_env(Provider provider);
std::string provider_model_env(Provider provider);
std::string provider_default_model(Provider provider);
std::string provider_host(Provider provider);

// Converts "openai", "gemini", or "claude" into a Provider enum value.
// Returns true on success and writes the result into `out`.
bool parse_provider(const std::string& name, Provider& out);

// Everything needed to make one API request and optionally capture its packets.
struct RequestConfig {
    Provider provider = Provider::OpenAI;
    std::string model;
    std::string prompt;
    std::string api_key;
    bool stream = false;
    // "" lets libcurl accept compressed responses (gzip/deflate/br/zstd).
    // "identity" asks the server not to compress the response.
    std::string accept_encoding;
    int max_tokens = 256;
    bool capture_packets = true;
    std::string capture_interface;  // empty = pick the default network interface automatically
};

// HTTP-level stats reported by libcurl (times are in milliseconds).
struct HttpMetrics {
    long http_status = 0;
    std::string http_version;
    std::string content_encoding;
    long long upload_bytes = 0;       // request body sent
    long long download_bytes = 0;     // response body received (before decompression)
    long long header_bytes_rx = 0;    // response HTTP headers received
    long long body_bytes_rx = 0;      // response body after decompression
    double dns_ms = 0.0;
    double connect_ms = 0.0;
    double tls_ms = 0.0;
    double ttft_ms = 0.0;             // time to first token (or first byte if not streaming)
    double total_ms = 0.0;
    uint64_t sse_chunks = 0;          // number of streaming JSON events received
};

// Token counts returned by the API response.
struct TokenUsage {
    long long input_tokens = 0;
    long long output_tokens = 0;
    long long total_tokens = 0;
    long long cached_tokens = 0;
    bool has_usage = false;
};

// Packet-level ("on the wire") stats captured by PcapPlusPlus.
// Includes Ethernet, IP, TCP, TLS, HTTP headers, and payload bytes.
struct WireMetrics {
    bool captured = false;
    std::string interface_name;
    std::string peer_ip;
    uint64_t packets_tx = 0;          // packets sent by us
    uint64_t packets_rx = 0;          // packets received from the API server
    uint64_t bytes_tx = 0;
    uint64_t bytes_rx = 0;
    std::string error;

    uint64_t total_bytes() const { return bytes_tx + bytes_rx; }
    uint64_t total_packets() const { return packets_tx + packets_rx; }
};

// Full result for one benchmark run.
struct BenchmarkResult {
    Provider provider = Provider::OpenAI;
    std::string model;
    std::string endpoint;
    bool stream = false;
    std::string accept_encoding;
    HttpMetrics http;
    TokenUsage tokens;
    WireMetrics wire;
    std::string response_text;
    std::string error;
};

}  // namespace netbench
