#include "rc_luma_order.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <random>
#include <vector>

namespace {
struct Candidate {
    float cost;
    unsigned slot;
    unsigned submission;
};

unsigned original_choice(const std::vector<Candidate> &issued) {
    std::array<const Candidate *, 4> warps{};
    for (const auto &item : issued) {
        auto &winner = warps[item.slot % warps.size()];
        if (!winner || item.cost < winner->cost) winner = &item;
    }
    const Candidate *winner = nullptr;
    for (const auto *item : warps)
        if (item && (!winner || item->cost < winner->cost)) winner = item;
    return winner->submission;
}

unsigned pool_choice(const std::vector<Candidate> &arrivals) {
    const Candidate *winner = &arrivals.front();
    for (const auto &item : arrivals) {
        if (rc_luma_precedes(item.cost, rc_luma_order(item.slot, item.submission),
                             winner->cost, rc_luma_order(winner->slot, winner->submission)))
            winner = &item;
    }
    return winner->submission;
}
}

int main() {
    const std::vector<Candidate> tied{{2.f, 1, 0}, {2.f, 4, 1}, {2.f, 0, 2}};
    if (original_choice(tied) != 1 || pool_choice(tied) != 1) return 1;

    int lane_checks = 0;
    for (int w : {4, 8, 16})
        for (int h : {4, 8, 16})
            for (int total = 0; total <= 77; ++total) {
                const int half_tasks = rc_luma_half_tasks(w, h, total);
                for (int t = 0; t < total; ++t) {
                    const int chunk_count = std::min(32, total - (t / 32) * 32);
                    const bool original_half = w <= 8 && h <= 8 && chunk_count > 4;
                    if ((t < half_tasks) != original_half) return 2;
                    ++lane_checks;
                }
            }

    std::mt19937 random(53);
    constexpr int layouts = 4096;
    for (int i = 0; i < layouts; ++i) {
        std::vector<Candidate> issued;
        const unsigned passes = 1 + random() % 4;
        for (unsigned pass = 0; pass < passes; ++pass) {
            const unsigned count = 1 + random() % 32;
            for (unsigned slot = 0; slot < count; ++slot)
                issued.push_back({float(random() % 12), slot, unsigned(issued.size())});
        }
        const auto expected = original_choice(issued);
        std::shuffle(issued.begin(), issued.end(), random);
        if (pool_choice(issued) != expected) return 3;
    }
    std::cout << layouts << " shuffled layouts match the original warp ordering\n";
    std::cout << lane_checks << " candidate positions retain the original warp width\n";
}
