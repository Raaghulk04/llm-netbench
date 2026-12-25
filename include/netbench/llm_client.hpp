#pragma once

#include "netbench/types.hpp"

// Sends a single request to OpenAI, Gemini, or Claude using libcurl,
// optionally records packet stats with WireCapture, and returns all metrics.

namespace netbench {

BenchmarkResult run_request(const RequestConfig& config);

}  // namespace netbench
