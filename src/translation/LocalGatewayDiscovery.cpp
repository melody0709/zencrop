#include "LocalGatewayDiscovery.h"

#include "AsyncHttpTransport.h"
#include "TranslationTextUtils.h"

#include <nlohmann/json.hpp>

#include <windows.h>

#include <algorithm>
#include <optional>
#include <set>
#include <thread>

namespace translation {
namespace {

using json = nlohmann::json;

constexpr int kProbeTimeoutMs = 1000;
constexpr int kCatalogTimeoutMs = 3000;
constexpr size_t kMaxCatalogBytes = 4u * 1024u * 1024u;
constexpr DWORD kCancelPollMs = 25;

bool IsCancelled(const std::atomic<bool>* cancelled) noexcept {
    return cancelled && cancelled->load(std::memory_order_acquire);
}

HttpResponse LoopbackGet(int port, const std::wstring& path,
                         const std::vector<std::wstring>& headers, int timeoutMs,
                         const std::atomic<bool>* cancelled) {
    if (IsCancelled(cancelled)) {
        return HttpResponse{0, {}, {}, {}, L"Request cancelled."};
    }
    HttpRequestOptions opts;
    opts.timeoutMs = timeoutMs;
    opts.receiveTimeoutMs = timeoutMs;
    opts.deadlineMs = timeoutMs + 300;
    opts.maxResponseBytes = kMaxCatalogBytes;
    // Security invariant: discovery uses AsyncHttpRequest which enforces
    // WINHTTP_ACCESS_TYPE_NO_PROXY on loopback and disables HTTP redirects.
    opts.allowRedirects = false;
    const std::wstring url = L"http://127.0.0.1:" + std::to_wstring(port) + path;
    HttpResponse result;
    HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto op = AsyncHttpRequest::StartGet(url, headers, opts, [&](HttpResponse resp) {
        result = std::move(resp);
        if (doneEvent) SetEvent(doneEvent);
    });
    if (op) {
        if (doneEvent && cancelled) {
            while (WaitForSingleObject(doneEvent, kCancelPollMs) == WAIT_TIMEOUT) {
                if (IsCancelled(cancelled)) {
                    op->Cancel();
                    break;
                }
            }
        }
        op->Join();
    }
    if (doneEvent) CloseHandle(doneEvent);
    return result;
}

bool ProbeMagpie(int port, DiscoveredLocalGateway& out, const std::atomic<bool>* cancelled) {
    if (IsCancelled(cancelled)) return false;
    const std::vector<std::wstring> headers = {L"Authorization: Bearer magpie-zencrop"};
    const HttpResponse hello = LoopbackGet(port, L"/api/hello", headers, kProbeTimeoutMs, cancelled);
    if (!hello.error.empty() || hello.statusCode != 200 || hello.body.empty()) return false;
    try {
        const json parsed = json::parse(hello.body);
        if (!parsed.is_object() || parsed.value("name", std::string{}) != "magpie") return false;
    } catch (const json::exception&) {
        return false;
    }

    if (IsCancelled(cancelled)) return false;
    const HttpResponse catalog = LoopbackGet(port, L"/v1/models", headers, kCatalogTimeoutMs, cancelled);
    if (!catalog.error.empty() || catalog.statusCode != 200 || catalog.body.empty()) return false;
    try {
        const json parsed = json::parse(catalog.body);
        if (!parsed.is_object() || !parsed.contains("data") || !parsed["data"].is_array()) return false;
        out.kind = LocalGatewayKind::Magpie;
        out.displayName = L"Magpie (127.0.0.1:" + std::to_wstring(port) + L")";
        out.port = port;
        out.endpointUrl = L"http://127.0.0.1:" + std::to_wstring(port) + L"/v1/chat/completions";
        std::set<std::wstring> seen;
        for (const auto& item : parsed["data"]) {
            if (!item.is_object() || !item.contains("id") || !item["id"].is_string()) continue;
            const std::wstring id = Utf8ToWide(item["id"].get<std::string>());
            if (id.empty() || !seen.insert(id).second) continue;
            out.models.push_back(id);
            if (item.contains("reasoning_levels") && item["reasoning_levels"].is_array()) {
                for (const auto& lvl : item["reasoning_levels"]) {
                    if (lvl.is_string() && lvl.get<std::string>() == "none") {
                        out.modelsSupportingNoReasoning.push_back(id);
                        break;
                    }
                }
            }
        }
        return true;
    } catch (const json::exception&) {
        return false;
    }
}

bool ProbeOllama(int port, DiscoveredLocalGateway& out, const std::atomic<bool>* cancelled) {
    if (IsCancelled(cancelled)) return false;
    const HttpResponse tags = LoopbackGet(port, L"/api/tags", {}, kProbeTimeoutMs, cancelled);
    if (!tags.error.empty() || tags.statusCode != 200 || tags.body.empty()) return false;
    try {
        const json parsed = json::parse(tags.body);
        if (!parsed.is_object() || !parsed.contains("models") || !parsed["models"].is_array()) return false;
        out.kind = LocalGatewayKind::Ollama;
        out.displayName = L"Ollama (127.0.0.1:" + std::to_wstring(port) + L")";
        out.port = port;
        out.endpointUrl = L"http://127.0.0.1:" + std::to_wstring(port) + L"/api/chat";
        std::set<std::wstring> seen;
        for (const auto& item : parsed["models"]) {
            if (!item.is_object() || !item.contains("name") || !item["name"].is_string()) continue;
            const std::wstring name = Utf8ToWide(item["name"].get<std::string>());
            if (!name.empty() && seen.insert(name).second) out.models.push_back(name);
        }
        return true;
    } catch (const json::exception&) {
        return false;
    }
}

bool ProbeOpenAiCompatible(int port, DiscoveredLocalGateway& out, const std::atomic<bool>* cancelled) {
    if (IsCancelled(cancelled)) return false;
    const HttpResponse resp = LoopbackGet(port, L"/v1/models", {}, kProbeTimeoutMs, cancelled);
    if (!resp.error.empty() || resp.statusCode != 200 || resp.body.empty()) return false;
    try {
        const json parsed = json::parse(resp.body);
        if (!parsed.is_object() || !parsed.contains("data") || !parsed["data"].is_array()) return false;
        out.kind = LocalGatewayKind::OpenAICompatible;
        out.displayName = L"Local OpenAI Gateway (127.0.0.1:" + std::to_wstring(port) + L")";
        out.port = port;
        out.endpointUrl = L"http://127.0.0.1:" + std::to_wstring(port) + L"/v1/chat/completions";
        std::set<std::wstring> seen;
        for (const auto& item : parsed["data"]) {
            if (!item.is_object() || !item.contains("id") || !item["id"].is_string()) continue;
            const std::wstring id = Utf8ToWide(item["id"].get<std::string>());
            if (!id.empty() && seen.insert(id).second) out.models.push_back(id);
        }
        return true;
    } catch (const json::exception&) {
        return false;
    }
}

} // namespace

std::vector<DiscoveredLocalGateway> DiscoverLocalLlmGateways(
    const std::vector<LocalGatewayProbeTarget>& customTargets,
    const std::atomic<bool>* cancelled) {
    if (IsCancelled(cancelled)) return {};
    std::vector<LocalGatewayProbeTarget> targets = customTargets;
    if (targets.empty()) {
        targets = {
            {LocalGatewayKind::Magpie, 3425},
            {LocalGatewayKind::Ollama, 11434},
            {LocalGatewayKind::OpenAICompatible, 1234},
            {LocalGatewayKind::OpenAICompatible, 8000},
        };
    }

    // Deduplicate valid targets while preserving declaration order, then probe
    // concurrently so closed loopback ports never multiply latency sequentially.
    std::vector<LocalGatewayProbeTarget> uniqueTargets;
    std::set<int> seenPorts;
    for (const auto& target : targets) {
        if (target.port < 1 || target.port > 65535) continue;
        if (!seenPorts.insert(target.port).second) continue;
        uniqueTargets.push_back(target);
    }

    std::vector<std::optional<DiscoveredLocalGateway>> slotResults(uniqueTargets.size());
    {
        std::vector<std::jthread> workers;
        workers.reserve(uniqueTargets.size());
        for (size_t idx = 0; idx < uniqueTargets.size(); ++idx) {
            const auto target = uniqueTargets[idx];
            workers.emplace_back([target, &slotResults, idx, cancelled]() {
                if (IsCancelled(cancelled)) return;
                DiscoveredLocalGateway gw;
                bool ok = false;
                switch (target.kind) {
                case LocalGatewayKind::Magpie:
                    ok = ProbeMagpie(target.port, gw, cancelled);
                    break;
                case LocalGatewayKind::Ollama:
                    ok = ProbeOllama(target.port, gw, cancelled);
                    break;
                case LocalGatewayKind::OpenAICompatible:
                    ok = ProbeOpenAiCompatible(target.port, gw, cancelled);
                    break;
                }
                if (ok && !IsCancelled(cancelled)) slotResults[idx] = std::move(gw);
            });
        }
    }

    std::vector<DiscoveredLocalGateway> discovered;
    for (auto& slot : slotResults) {
        if (slot.has_value()) discovered.push_back(std::move(*slot));
    }
    return discovered;
}

} // namespace translation
