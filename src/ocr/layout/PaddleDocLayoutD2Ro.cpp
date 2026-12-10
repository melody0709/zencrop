#include "PaddleDocLayoutD2Ro.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>

namespace {

struct DirectedEdge {
    int from = 0;
    int to = 0;
    double confidence = 0.0;
};

double StableSigmoid(double x)
{
    if (!std::isfinite(x)) {
        return x > 0.0 ? 1.0 : 0.0;
    }
    if (x >= 0.0) {
        const double z = std::exp(-x);
        return 1.0 / (1.0 + z);
    }
    const double z = std::exp(x);
    return z / (1.0 + z);
}

// Finds the first directed cycle using DFS matching PaddleX `_find_cycle`.
bool FindCycle(
    int n,
    const std::vector<std::vector<int>>& adj,
    std::vector<int>& outCycle)
{
    outCycle.clear();
    std::vector<uint8_t> visited(static_cast<size_t>(n), 0);
    std::vector<uint8_t> recStack(static_cast<size_t>(n), 0);
    std::vector<int> path;
    path.reserve(static_cast<size_t>(n));

    auto dfs = [&](auto&& self, int vertex) -> bool {
        visited[static_cast<size_t>(vertex)] = 1;
        recStack[static_cast<size_t>(vertex)] = 1;
        path.push_back(vertex);
        for (int neighbor : adj[static_cast<size_t>(vertex)]) {
            if (!visited[static_cast<size_t>(neighbor)]) {
                if (self(self, neighbor)) return true;
            } else if (recStack[static_cast<size_t>(neighbor)]) {
                auto it = std::find(path.begin(), path.end(), neighbor);
                outCycle.assign(it, path.end());
                return true;
            }
        }
        path.pop_back();
        recStack[static_cast<size_t>(vertex)] = 0;
        return false;
    };

    for (int node = 0; node < n; ++node) {
        if (!visited[static_cast<size_t>(node)]) {
            if (dfs(dfs, node)) return true;
        }
    }
    return false;
}

// Greedily removes lowest-confidence edge in each detected cycle to yield a DAG.
std::vector<std::pair<int, int>> RemoveCycles(
    int n,
    std::vector<DirectedEdge> edges)
{
    std::vector<uint8_t> alive(edges.size(), 1);
    std::vector<std::vector<int>> adj(static_cast<size_t>(n));
    std::vector<int> cycle;

    for (;;) {
        for (auto& list : adj) list.clear();
        for (size_t idx = 0; idx < edges.size(); ++idx) {
            if (alive[idx]) {
                adj[static_cast<size_t>(edges[idx].from)].push_back(edges[idx].to);
            }
        }
        if (!FindCycle(n, adj, cycle) || cycle.empty()) break;

        size_t minEdgeIdx = edges.size();
        double minConf = 1e8;
        for (size_t c = 0; c < cycle.size(); ++c) {
            const int u = cycle[c];
            const int v = cycle[(c + 1) % cycle.size()];
            for (size_t idx = 0; idx < edges.size(); ++idx) {
                if (!alive[idx]) continue;
                if (edges[idx].from == u && edges[idx].to == v) {
                    if (edges[idx].confidence < minConf) {
                        minConf = edges[idx].confidence;
                        minEdgeIdx = idx;
                    }
                    break;
                }
            }
        }
        if (minEdgeIdx < edges.size()) {
            alive[minEdgeIdx] = 0;
        } else {
            break;
        }
    }

    std::vector<std::pair<int, int>> dagEdges;
    dagEdges.reserve(edges.size());
    for (size_t idx = 0; idx < edges.size(); ++idx) {
        if (alive[idx]) dagEdges.emplace_back(edges[idx].from, edges[idx].to);
    }
    return dagEdges;
}

// Kahn's topological sort with Borda count tie-breaking from relScores.
std::vector<int> TopologicalSortBorda(
    int n,
    const std::vector<std::pair<int, int>>& edges,
    const std::vector<double>& relMatrix)
{
    std::vector<int> inDegree(static_cast<size_t>(n), 0);
    std::vector<std::vector<int>> adj(static_cast<size_t>(n));
    for (const auto& [u, v] : edges) {
        adj[static_cast<size_t>(u)].push_back(v);
        inDegree[static_cast<size_t>(v)]++;
    }

    std::vector<int> candidates;
    candidates.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        if (inDegree[static_cast<size_t>(i)] == 0) candidates.push_back(i);
    }

    std::vector<int> result;
    result.reserve(static_cast<size_t>(n));
    while (!candidates.empty()) {
        int best = candidates[0];
        if (candidates.size() > 1) {
            best = -1;
            double bestScore = -1.0;
            for (int c : candidates) {
                double score = 0.0;
                const size_t rowBase = static_cast<size_t>(c) * static_cast<size_t>(n);
                for (int o : candidates) {
                    if (o != c) score += relMatrix[rowBase + static_cast<size_t>(o)];
                }
                if (score > bestScore || (score == bestScore && (best < 0 || c < best))) {
                    bestScore = score;
                    best = c;
                }
            }
        }
        auto it = std::find(candidates.begin(), candidates.end(), best);
        if (it != candidates.end()) candidates.erase(it);
        result.push_back(best);
        for (int neighbor : adj[static_cast<size_t>(best)]) {
            inDegree[static_cast<size_t>(neighbor)]--;
            if (inDegree[static_cast<size_t>(neighbor)] == 0) {
                candidates.push_back(neighbor);
            }
        }
    }
    return result;
}

std::vector<std::vector<int>> FindConnectedComponents(
    int n,
    const std::vector<std::pair<int, int>>& edges)
{
    std::vector<int> parent(static_cast<size_t>(n));
    std::iota(parent.begin(), parent.end(), 0);

    auto findRoot = [&](int x) {
        while (parent[static_cast<size_t>(x)] != x) {
            parent[static_cast<size_t>(x)] = parent[static_cast<size_t>(parent[static_cast<size_t>(x)])];
            x = parent[static_cast<size_t>(x)];
        }
        return x;
    };

    for (const auto& [u, v] : edges) {
        const int ru = findRoot(u);
        const int rv = findRoot(v);
        if (ru != rv) parent[static_cast<size_t>(ru)] = rv;
    }

    // Preserve deterministic discovery order matching Python dict insertion order.
    std::vector<int> rootOrder;
    std::vector<int> rootToComp(static_cast<size_t>(n), -1);
    std::vector<std::vector<int>> components;
    for (int i = 0; i < n; ++i) {
        const int r = findRoot(i);
        if (rootToComp[static_cast<size_t>(r)] < 0) {
            rootToComp[static_cast<size_t>(r)] = static_cast<int>(components.size());
            rootOrder.push_back(r);
            components.emplace_back();
        }
        components[static_cast<size_t>(rootToComp[static_cast<size_t>(r)])].push_back(i);
    }
    return components;
}

} // namespace

std::vector<int> ComputePaddleDocD2RoOrder(
    const std::vector<int64_t>& queryIndices,
    const float* relLogits,
    const float* roorLogits,
    size_t queryCount)
{
    const size_t k = queryIndices.size();
    if (k == 0) return {};
    if (k == 1) return { 0 };
    if (!relLogits || !roorLogits || queryCount == 0) {
        std::vector<int> seq(k);
        std::iota(seq.begin(), seq.end(), 0);
        return seq;
    }

    // np.unique(qi, return_inverse=True): sorted unique query indices.
    std::vector<int64_t> uniqueQi = queryIndices;
    std::sort(uniqueQi.begin(), uniqueQi.end());
    uniqueQi.erase(std::unique(uniqueQi.begin(), uniqueQi.end()), uniqueQi.end());

    for (int64_t q : uniqueQi) {
        if (q < 0 || static_cast<size_t>(q) >= queryCount) {
            std::vector<int> seq(k);
            std::iota(seq.begin(), seq.end(), 0);
            return seq;
        }
    }

    const int n = static_cast<int>(uniqueQi.size());
    std::vector<size_t> invMap(k, 0);
    for (size_t i = 0; i < k; ++i) {
        auto it = std::lower_bound(uniqueQi.begin(), uniqueQi.end(), queryIndices[i]);
        invMap[i] = static_cast<size_t>(it - uniqueQi.begin());
    }

    if (n <= 1) {
        return std::vector<int>(k, 0);
    }

    // Step 1: Extract submatrices and threshold ROOR logits (> 0, off-diagonal).
    std::vector<DirectedEdge> candidateEdges;
    std::vector<double> relScores(static_cast<size_t>(n) * static_cast<size_t>(n), 0.0);
    std::vector<double> nodeVotes(static_cast<size_t>(n), 0.0);

    for (int i = 0; i < n; ++i) {
        const size_t qiRow = static_cast<size_t>(uniqueQi[static_cast<size_t>(i)]) * queryCount;
        for (int j = 0; j < n; ++j) {
            if (i == j) continue;
            const size_t qjCol = static_cast<size_t>(uniqueQi[static_cast<size_t>(j)]);
            const double roorVal = static_cast<double>(roorLogits[qiRow + qjCol]);
            if (roorVal > 0.0) {
                candidateEdges.push_back({ i, j, roorVal });
            }
            const double relVal = StableSigmoid(static_cast<double>(relLogits[qiRow + qjCol]));
            relScores[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(j)] = relVal;
            nodeVotes[static_cast<size_t>(j)] += relVal;
        }
    }

    // Step 2: Remove cycles greedily.
    const auto dagEdges = RemoveCycles(n, std::move(candidateEdges));

    // Step 3: Connected components.
    const auto components = FindConnectedComponents(n, dagEdges);

    // Step 4 & 5: Topological sort within each component.
    std::vector<std::vector<int>> compSequences(components.size());
    std::vector<int> oldToNew(static_cast<size_t>(n), -1);

    for (size_t ci = 0; ci < components.size(); ++ci) {
        const auto& comp = components[ci];
        if (comp.size() == 1) {
            compSequences[ci] = comp;
            continue;
        }
        std::vector<int> sortedComp = comp;
        std::sort(sortedComp.begin(), sortedComp.end());
        const int m = static_cast<int>(sortedComp.size());
        for (int local = 0; local < m; ++local) {
            oldToNew[static_cast<size_t>(sortedComp[static_cast<size_t>(local)])] = local;
        }

        std::vector<std::pair<int, int>> mappedEdges;
        for (const auto& [u, v] : dagEdges) {
            const int nu = oldToNew[static_cast<size_t>(u)];
            const int nv = oldToNew[static_cast<size_t>(v)];
            if (nu >= 0 && nv >= 0) mappedEdges.emplace_back(nu, nv);
        }

        std::vector<double> localRel(static_cast<size_t>(m) * static_cast<size_t>(m), 0.0);
        for (int a = 0; a < m; ++a) {
            const size_t srcRow = static_cast<size_t>(sortedComp[static_cast<size_t>(a)]) * static_cast<size_t>(n);
            for (int b = 0; b < m; ++b) {
                localRel[static_cast<size_t>(a) * static_cast<size_t>(m) + static_cast<size_t>(b)] =
                    relScores[srcRow + static_cast<size_t>(sortedComp[static_cast<size_t>(b)])];
            }
        }

        const std::vector<int> localOrder = TopologicalSortBorda(m, mappedEdges, localRel);
        compSequences[ci].reserve(localOrder.size());
        for (int localIdx : localOrder) {
            compSequences[ci].push_back(sortedComp[static_cast<size_t>(localIdx)]);
        }

        for (int node : sortedComp) oldToNew[static_cast<size_t>(node)] = -1;
    }

    // Step 6: Sort components by ascending mean node_votes.
    std::vector<std::pair<double, size_t>> compAvg;
    compAvg.reserve(components.size());
    for (size_t ci = 0; ci < components.size(); ++ci) {
        double sum = 0.0;
        for (int node : components[ci]) sum += nodeVotes[static_cast<size_t>(node)];
        compAvg.emplace_back(sum / static_cast<double>(components[ci].size()), ci);
    }
    std::stable_sort(compAvg.begin(), compAvg.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });

    // Step 7: Build position-index array and map back via invMap.
    std::vector<int> subPos(static_cast<size_t>(n), 0);
    int rank = 0;
    for (const auto& [avg, ci] : compAvg) {
        (void)avg;
        for (int node : compSequences[ci]) {
            subPos[static_cast<size_t>(node)] = rank++;
        }
    }

    std::vector<int> result(k, 0);
    for (size_t i = 0; i < k; ++i) {
        result[i] = subPos[invMap[i]];
    }
    return result;
}
