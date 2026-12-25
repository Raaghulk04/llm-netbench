# llm-netbench

Token-to-wire efficiency benchmark for **OpenAI**, **Gemini**, and **Claude**.
Measures actual network ("wire") KB with PcapPlusPlus alongside HTTP payload sizes,
compression, timing, and token usage from libcurl.

## Code Map (recommended reading order)

| File | What it does |
|------|--------------|
| [include/netbench/types.hpp](include/netbench/types.hpp) | Shared structs (`RequestConfig`, `HttpMetrics`, `TokenUsage`, `WireMetrics`, `BenchmarkResult`). |
| [src/main.cpp](src/main.cpp) | CLI flags, runs selected providers, prints comparison table, saves JSON. |
| [src/llm_client.cpp](src/llm_client.cpp) | Builds native requests for OpenAI/Gemini/Claude, sends via libcurl, parses replies/SSE. |
| [src/wire_capture.cpp](src/wire_capture.cpp) | Captures TCP packets to the API server IP/port using PcapPlusPlus. |

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

## Run

```bash
export OPENAI_API_KEY="..."
export GEMINI_API_KEY="..."
export ANTHROPIC_API_KEY="..."

# Optional one-time permission for packet capture without sudo:
sudo setcap cap_net_raw,cap_net_admin=eip ./build/llm-netbench

# Compare all configured providers:
./build/llm-netbench --all

# Compare streaming vs. uncompressed:
./build/llm-netbench --all --stream --json results/stream.json
./build/llm-netbench --all --encoding identity --json results/uncompressed.json
```
