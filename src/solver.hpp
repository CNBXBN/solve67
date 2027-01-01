#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <stdexcept>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#endif
#include "gpu.hpp"
using namespace std;
using I = int64_t;
using Clock = chrono::steady_clock;
static int workers() {
    return min(16u, max(1u, thread::hardware_concurrency()));
}
static double elapsed(Clock::time_point t) {
    return chrono::duration<double, milli>(Clock::now() - t).count();
}
static bool valid(const string &s) {
    return !s.empty() && s.size() <= 13 && s.find_first_not_of("0123456789") == string::npos &&
           (s.size() < 13 || s <= "1145141919810");
}
// For a substring of length l, |numerator|+denominator <= 10^l:
// each binary operation bounds this norm by the product of its operands'
// norms. Inverse search starts with norm 68. Signed 64 bits suffice.
struct Q {
    I n = 0, d = 1;
    bool operator==(Q b) const { return n == b.n && d == b.d; }
    Q norm() const {
        if (!n)
            return {0, 1};
        if (d == 1)
            return *this;
        I g = std::gcd(n, d);
        if (d < 0)
            g = -g;
        return {n / g, d / g};
    }
};
struct Hash {
    size_t operator()(Q x) const {
        return uint64_t(x.n) * 11995408973635179863ull + uint64_t(x.d) * 10150724397891781847ull;
    }
};
static Q calc(Q x, int op, Q y) {
    switch (op) {
    case 0:
        return {x.n * y.d + y.n * x.d, x.d * y.d};
    case 1:
        return {x.n * y.d - y.n * x.d, x.d * y.d};
    case 2:
        return {x.n * y.n, x.d * y.d};
    default:
        return {x.n * y.d, x.d * y.n};
    }
}
// Independent parser used before publishing any CPU or GPU candidate.
struct Check {
    const string &s;
    size_t i = 0;
    Q parse(int level) {
        if (!level) {
            if (i < s.size() && s[i] == '(') {
                ++i;
                Q q = parse(2);
                if (i == s.size() || s[i++] != ')')
                    throw 1;
                return q;
            }
            size_t p = i;
            I x = 0;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9')
                x = x * 10 + s[i++] - '0';
            if (p == i)
                throw 1;
            return {x, 1};
        }
        Q q = parse(level - 1);
        while (i < s.size()) {
            char c = s[i];
            int o = c == '+' ? 0 : c == '-' ? 1 : c == '*' ? 2 : c == '/' ? 3 : 4;
            if (o == 4 || level != (o < 2 ? 2 : 1))
                break;
            ++i;
            Q b = parse(level - 1);
            if (o == 3 && !b.n)
                throw 1;
            q = calc(q, o, b);
        }
        return q;
    }
    bool verify(const string &ds) {
        string digits;
        for (char c : s)
            if (c >= '0' && c <= '9')
                digits += c;
        if (ds != digits)
            return false;
        try {
            Q q = parse(2);
            return i == s.size() && q.n == 67 * q.d;
        } catch (...) {
            return false;
        }
    }
};
static int priority(int op) {
    return op < 2 ? 1 : 2;
}
static int context(int op, bool left) {
    return left ? (op < 2 ? 0 : 3) : (op < 2 ? op + 1 : op + 2);
}
// Rows are the parent context. Columns are literal, sum, product.
// -1 suppresses equivalent reassociation, 2 counts both brackets.
static constexpr int wrap[6][3] = {{0, 0, 0}, {0, -1, 0}, {0, 2, 0}, {0, 2, 0}, {0, 2, -1}, {0, 2, 2}};
static string group(const string &s, int g) {
    return g ? "(" + s + ")" : s;
}
struct Entry {
    Q v;
    string f;
    int pr, cost;
    bool par;
    int prev;
};
struct Table {
    vector<Entry> all;
    unordered_map<Q, int, Hash> head;
    void add(Q v, string f, int pr, bool par) {
        auto it = head.emplace(v, -1).first;
        int count = 0;
        for (int j = it->second; j >= 0; j = all[j].prev)
            if (all[j].pr == pr && all[j].par == par && ++count >= 24)
                return;
        int c = 0;
        for (char x : f)
            c += (x < '0' || x > '9');
        all.push_back({v, std::move(f), pr, c, par, it->second});
        it->second = int(all.size() - 1);
    }
    void finish() {
        stable_sort(all.begin(), all.end(), [](const Entry &a, const Entry &b) { return a.cost < b.cost; });
        head.clear();
        for (int j = int(all.size()) - 1; j >= 0; j--) {
            auto it = head.emplace(all[j].v, -1).first;
            all[j].prev = it->second;
            it->second = j;
        }
    }
};
struct Status {
    atomic<bool> stop{false}, done{false};
    atomic<int> layer{0}, verified{-1}, gpu{0};
    atomic<uint64_t> tested{0};
    mutex lock;
    vector<string> answers;
    string error;
    double first = -1, total = 0;
    Clock::time_point start = Clock::now();
};
template <class F> static void parallel(int count, F fn) {
    atomic<int> next{0};
    vector<thread> pool;
    auto run = [&]() {
        for (;;) {
            int i = next++;
            if (i >= count)
                return;
            fn(i);
        }
    };
    for (int i = 1; i < min(count, workers()); ++i) {
        try {
            pool.emplace_back(run);
        } catch (...) {
            break;
        }
    }
    run();
    for (auto &t : pool)
        t.join();
}
struct Link {
    const Link *up;
    const Entry *side;
    bool left;
    int groupSide, groupOuter, op;
    string render(string f) const {
        for (auto t = this; t; t = t->up) {
            string a = group(t->side->f, t->groupSide);
            char c = "+-*/"[t->op];
            f = group(t->left ? a + c + f : f + c + a, t->groupOuter);
        }
        return f;
    }
};
struct Solver {
    static constexpr int SMALL = 6;
    string ds;
    int n;
    Status &st;
    Table tab[14][14];
    I lit[14][14]{}, pow10[14]{1};
    atomic<bool> limited{false};
    Clock::time_point deadline;
    Solver(string s, Status &status) : ds(std::move(s)), n(int(ds.size())), st(status) {
        for (int i = 0; i < n; i++) {
            pow10[i + 1] = pow10[i] * 10;
            for (int j = i + 1; j <= n; j++)
                lit[i][j] = lit[i][j - 1] * 10 + ds[j - 1] - '0';
        }
    }
    // Insert in nondecreasing cost to retain cheapest representatives.
    void build(int i, int j) {
        auto &t = tab[i][j];
        t.add({lit[i][j], 1}, ds.substr(i, j - i), 0, false);
        struct Pair {
            const Entry *x, *y;
            int op, a, b;
        };
        vector<Pair> buckets[18];
        for (int k = i + 1; k < j; k++)
            for (auto &x : tab[i][k].all)
                for (auto &y : tab[k][j].all)
                    for (int op = 0; op < 4; op++) {
                        if (op == 3 && !y.v.n)
                            continue;
                        int a = wrap[context(op, true)][x.pr], b = wrap[context(op, false)][y.pr];
                        if (a < 0 || b < 0)
                            continue;
                        buckets[1 + x.cost + y.cost + a + b].push_back({&x, &y, op, a, b});
                    }
        for (auto &bucket : buckets)
            for (auto &v : bucket) {
                auto &x = *v.x;
                auto &y = *v.y;
                t.add(calc(x.v, v.op, y.v).norm(), group(x.f, v.a) + "+-*/"[v.op] + group(y.f, v.b),
                      priority(v.op), x.par || y.par || v.a || v.b);
            }
        t.finish();
    }
    static bool inverse(Q target, Q side, int op, bool left, Q &out) {
        switch (op) {
        case 0:
            out = calc(target, 1, side);
            break;
        case 1:
            out = left ? calc(side, 1, target) : calc(target, 0, side);
            break;
        case 2:
            if (!side.n) {
                out = {0, 0};
                return !target.n;
            }
            out = calc(target, 3, side);
            break;
        default:
            if (!left) {
                if (!side.n)
                    return false;
                out = calc(target, 2, side);
            } else {
                if (!target.n) {
                    out = {1, 0};
                    return !side.n;
                }
                if (!side.n)
                    return false;
                out = calc(side, 3, target);
            }
        }
        return true;
    }
    struct Batch {
        vector<string> out;
        unsigned ticks = 0;
    };
    // Traverse longer intervals backwards from the target. Every split
    // has a side of at most 6 digits, so only those tables need to be built.
    void seek(int i, int j, Q want, int cost, int ctx, bool need, const Link *path, Batch &batch,
              int top = 0, int shard = 0, int stride = 1) {
        if (cost < 0 || (need && cost < 3) || limited || st.stop)
            return;
        if ((++batch.ticks & 4095) == 0 && Clock::now() > deadline) {
            limited = true;
            return;
        }
        auto emit = [&](const string &f, int outer) {
            string a = group(f, outer);
            batch.out.push_back(path ? path->render(a) : a);
        };
        // Multiplication by zero (or zero over a nonzero denominator).
        // The literal is always an optimal free operand.
        if (!want.d) {
            if (!cost && !need && (!want.n || lit[i][j]))
                emit(ds.substr(i, j - i), 0);
            return;
        }
        if (j - i <= SMALL) {
            auto &t = tab[i][j];
            auto it = t.head.find(want);
            if (it == t.head.end())
                return;
            for (int z = it->second; z >= 0; z = t.all[z].prev) {
                auto &e = t.all[z];
                if (e.cost > cost)
                    break;
                int g = wrap[ctx][e.pr];
                if (g >= 0 && e.cost + g == cost && (!need || g || e.par))
                    emit(e.f, g);
            }
            return;
        }
        if (!cost) {
            if (want.d == 1 && want.n == lit[i][j])
                emit(ds.substr(i, j - i), 0);
            return;
        }
        for (int k = top ? top : i + 1; k < (top ? top + 1 : j); k++) {
            bool left = k - i <= j - k;
            int a = left ? k : i, b = left ? j : k;
            auto &side = left ? tab[i][k].all : tab[k][j].all;
            for (int op = 0; op < 4; op++) {
                int g = wrap[ctx][priority(op)], rem = cost - 1 - g;
                if (g < 0 || rem < 0)
                    continue;
                int cs = context(op, left), cb = context(op, !left);
                for (int z = shard; z < int(side.size()); z += stride) {
                    auto &x = side[z];
                    if (x.cost > rem || limited || st.stop)
                        break;
                    int gs = wrap[cs][x.pr];
                    if (gs < 0)
                        continue;
                    int rest = rem - x.cost - gs;
                    bool par = need && !g && !x.par && !gs;
                    if (rest < 0 || (par && rest < 3))
                        continue;
                    Q y;
                    if (!inverse(want, x.v, op, left, y))
                        continue;
                    if (y.d) {
                        y = y.norm();
                        if (abs(y.n) + y.d > pow10[b - a])
                            continue;
                    }
                    if (!rest && y.d && (y.d != 1 || y.n != lit[a][b]))
                        continue;
                    Link link{path, &x, left, gs, g, op};
                    seek(a, b, y, rest, cb, par, &link, batch);
                    if (batch.out.size() >= 6000)
                        return;
                }
            }
        }
    }
    // Strings with many zeros frequently have very few reachable rational
    // values but millions of equivalent expressions. Prove impossibility
    // with a bounded value-only DP before continuing the layered search.
    bool impossible() {
        unordered_set<Q, Hash> reach[14][14];
        unsigned pairs = 0;
        for (int l = 1; l <= n; l++)
            for (int i = 0; i + l <= n; i++) {
                int j = i + l;
                auto &r = reach[i][j];
                r.insert({lit[i][j], 1});
                for (int k = i + 1; k < j; k++)
                    for (auto a : reach[i][k])
                        for (auto b : reach[k][j]) {
                            if (++pairs > 650000 || st.stop)
                                return false;
                            for (int op = 0; op < 4; op++) {
                                if (op == 3 && !b.n)
                                    continue;
                                Q v = calc(a, op, b).norm();
                                if (l == n) {
                                    if (v == Q{67, 1})
                                        return false;
                                } else
                                    r.insert(v);
                            }
                        }
            }
        return lit[0][n] != 67;
    }
    void run(OpenCL &cl, int idx, int maxAnswers = 5000) {
        bool use = idx >= 0;
        if (use)
            st.gpu = 1;
        int maxCost = max(0, 3 * n - 5);
        for (int len = 1; len <= min(SMALL, n) && !st.stop; len++)
            parallel(n - len + 1, [&](int i) { build(i, i + len); });
        if (use && !st.stop) {
            use = cl.init(idx);
            st.gpu = use ? 2 : -1;
        }
        for (int cost = 0; cost <= maxCost && !st.stop; cost++) {
            st.layer = cost;
            if (cost == 5 && n >= 8 && st.first < 0 && count(ds.begin(), ds.end(), '0') >= 4 &&
                impossible())
                break;
            int extraMs = maxAnswers > 5000 ? 9000 : 1900;
            deadline =
                st.first < 0 ? Clock::time_point::max() : Clock::now() + chrono::milliseconds(extraMs);
            bool on = use && cost < n;
            vector<string> hits;
            if (on) {
                uint64_t tested = 0;
                if (!cl.scan(ds, cost, hits, st.stop, tested)) {
                    use = on = false;
                    st.gpu = -1;
                    cl.reset();
                    hits.clear();
                }
                st.tested += tested;
            }
            if (!on || cost >= 3) {
                int stride = n > SMALL ? 8 : 1;
                vector<Batch> batches(n > SMALL && cost ? (n - 1) * stride : 1);
                parallel(int(batches.size()), [&](int x) {
                    seek(0, n, {67, 1}, cost, 0, on, nullptr, batches[x],
                         batches.size() == 1 ? 0 : x / stride + 1, x % stride, stride);
                });
                for (auto &b : batches)
                    hits.insert(hits.end(), b.out.begin(), b.out.end());
            }
            if (st.stop)
                break;
            sort(hits.begin(), hits.end());
            hits.erase(unique(hits.begin(), hits.end()), hits.end());
            stable_sort(hits.begin(), hits.end(), [](auto &a, auto &b) {
                auto score = [](const string &f) {
                    int x = 0;
                    for (size_t i = 0; i < f.size(); ++i) {
                        if (f[i] == '0' && (!i || f[i - 1] < '0' || f[i - 1] > '9') && i + 1 < f.size() &&
                            f[i + 1] >= '0' && f[i + 1] <= '9')
                            x += 100;
                        if (f[i] == '(')
                            x += 10;
                        if (f[i] == '/' || f[i] == '*')
                            ++x;
                    }
                    return x;
                };
                return score(a) < score(b);
            });
            {
                lock_guard<mutex> guard(st.lock);
                for (auto &f : hits) {
                    if (int(st.answers.size()) >= maxAnswers)
                        break;
                    if (Check{f}.verify(ds)) {
                        if (st.first < 0)
                            st.first = elapsed(st.start);
                        st.answers.push_back(f);
                    }
                }
                if (!limited)
                    st.verified = cost;
            }
            if (limited || int(st.answers.size()) >= maxAnswers ||
                (st.first >= 0 && elapsed(st.start) - st.first > extraMs - 200))
                break;
        }
    }
};
static void solve(const string &s, OpenCL &cl, int device, Status &st, int maxAnswers = 5000) {
    try {
        if (!valid(s))
            throw invalid_argument("invalid input");
        Solver solver(s, st);
        solver.run(cl, device, maxAnswers);
    } catch (const exception &e) {
        lock_guard<mutex> guard(st.lock);
        st.error = e.what();
    }
    {
        lock_guard<mutex> guard(st.lock);
        st.total = elapsed(st.start);
    }
    st.done = true;
}
