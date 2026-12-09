#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace translation {

enum class LocalGatewayKind {
    Ollama,
    Magpie,
    OpenAICompatible,
};

struct DiscoveredLocalGateway {
    LocalGatewayKind kind = LocalGatewayKind::OpenAICompatible;
    std::wstring displayName;
    int port = 0;
    std::wstring endpointUrl;
    std::vector<std::wstring> models;
    // Models that advertised `"none"` in `reasoning_levels` (e.g. Magpie gateway).
    std::vector<std::wstring> modelsSupportingNoReasoning;
};

struct LocalGatewayProbeTarget {
    LocalGatewayKind kind = LocalGatewayKind::OpenAICompatible;
    int port = 0;
};

// Probes verified loopback-only (`127.0.0.1`) LLM gateways with HTTP redirects
// disabled and short timeouts (1s probe / 3s catalog). When `cancelled` becomes
// true, all in-flight loopback probes are actively cancelled for fast teardown.
std::vector<DiscoveredLocalGateway> DiscoverLocalLlmGateways(
    const std::vector<LocalGatewayProbeTarget>& customTargets = {},
    const std::atomic<bool>* cancelled = nullptr);

} // namespace translation
