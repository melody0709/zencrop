#include "ocr/layout/PaddleDocLayoutD2Ro.h"

#include <iostream>
#include <vector>

static int g_fail = 0;
static void Expect(bool cond, const char* name) {
    if (!cond) { std::cerr << "FAIL " << name << "\n"; ++g_fail; }
    else { std::cout << "PASS " << name << "\n"; }
}

int main() {
    // 1. Simple chain: 2 -> 0 -> 1
    {
        const size_t Q = 3;
        std::vector<float> roor(Q * Q, -10.0f);
        std::vector<float> rel(Q * Q, 0.0f);
        roor[2 * Q + 0] = 5.0f;
        roor[0 * Q + 1] = 4.0f;
        const auto order = ComputePaddleDocD2RoOrder({ 0, 1, 2 }, rel.data(), roor.data(), Q);
        Expect(order.size() == 3 && order[2] == 0 && order[0] == 1 && order[1] == 2,
            "chain DAG 2->0->1 produces ranks [1,2,0]");
    }

    // 2. Cycle breaking: 0 -> 1 (conf 5), 1 -> 2 (conf 4), 2 -> 0 (conf 1, weakest -> removed!)
    {
        const size_t Q = 3;
        std::vector<float> roor(Q * Q, -10.0f);
        std::vector<float> rel(Q * Q, 0.0f);
        roor[0 * Q + 1] = 5.0f;
        roor[1 * Q + 2] = 4.0f;
        roor[2 * Q + 0] = 1.0f;
        const auto order = ComputePaddleDocD2RoOrder({ 0, 1, 2 }, rel.data(), roor.data(), Q);
        Expect(order.size() == 3 && order[0] == 0 && order[1] == 1 && order[2] == 2,
            "cycle breaks weakest edge (2->0) to yield 0->1->2");
    }

    // 3. Extreme masked logits (-10010, +134) stay numerically stable (no NaN/Inf).
    {
        const size_t Q = 4;
        std::vector<float> roor(Q * Q, -10010.0f);
        std::vector<float> rel(Q * Q, -10010.0f);
        // Node 3 beats node 1 via rel_logits (+134), disconnected components.
        rel[3 * Q + 1] = 134.0f;
        rel[1 * Q + 3] = -134.0f;
        const auto order = ComputePaddleDocD2RoOrder({ 1, 3 }, rel.data(), roor.data(), Q);
        // node_votes[1] = sigmoid(+134) = 1.0; node_votes[3] = sigmoid(-134) = 0.0
        // Smaller mean node_votes comes FIRST -> node 3 rank 0, node 1 rank 1!
        Expect(order.size() == 2 && order[1] == 0 && order[0] == 1,
            "extreme +-1e4 logits stay finite and order components by mean node_votes");
    }

    // 4. Duplicate query indices receive identical rank.
    {
        const size_t Q = 6;
        std::vector<float> roor(Q * Q, -5.0f);
        std::vector<float> rel(Q * Q, 0.0f);
        roor[5 * Q + 2] = 3.0f;
        const auto order = ComputePaddleDocD2RoOrder({ 5, 5, 2 }, rel.data(), roor.data(), Q);
        Expect(order.size() == 3 && order[0] == order[1] && order[0] == 0 && order[2] == 1,
            "duplicate query index shares same D2RO rank");
    }

    if (g_fail) return 1;
    std::cout << "ALL PASSED\n";
    return 0;
}
