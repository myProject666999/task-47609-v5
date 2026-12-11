// 性能基准：对照需求中的吞吐、延迟、可扩展性、载入耗时、内存与热更新指标。
// 用法：./bench_runner
#include "sw/scanner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

using clock_ = std::chrono::steady_clock;
using sw::Entry;
using sw::Scanner;

static double mb_per_s(double bytes, double sec) {
    return bytes / (1024.0 * 1024.0) / sec;
}

// 构造 5 万条贴近真实的混合词条（中文/英文/混合，长度 2~32）
static std::vector<Entry> make_dict(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<Entry> out;
    out.reserve(n);
    static const char en[] = "abcdefghijklmnopqrstuvwxyz";
    auto rand_cn = [&](std::string& w) {
        w.push_back(char(0xE0 + std::uniform_int_distribution<int>(0, 4)(rng)));
        w.push_back(char(std::uniform_int_distribution<int>(0x80, 0xBF)(rng)));
        w.push_back(char(std::uniform_int_distribution<int>(0x80, 0xBF)(rng)));
    };
    while (out.size() < n) {
        size_t len = std::uniform_int_distribution<size_t>(2, 32)(rng);
        std::string w;
        int kind = std::uniform_int_distribution<int>(0, 2)(rng);
        while (w.size() < len) {
            if (kind == 0)
                w.push_back(en[std::uniform_int_distribution<int>(0, 25)(rng)]);
            else if (kind == 1)
                rand_cn(w);
            else {
                if (std::uniform_int_distribution<int>(0, 1)(rng))
                    w.push_back(en[std::uniform_int_distribution<int>(0, 25)(rng)]);
                else
                    rand_cn(w);
            }
        }
        if (w.size() > 32) w.resize(32);
        bool ic = std::uniform_int_distribution<int>(0, 4)(rng) == 0; // 约 1/5 忽略大小写
        out.push_back({std::move(w), ic});
    }
    return out;
}

// 普通中文网页风格文本（含 ASCII 标点/标签与中文）
static std::string make_web_text(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::string s;
    s.reserve(n);
    static const char punc[] = " ,.</p>the and http://.com \n";
    while (s.size() < n) {
        int pick = std::uniform_int_distribution<int>(0, 9)(rng);
        if (pick < 6) { // 中文（3 字节）
            s.push_back(char(0xE4 + std::uniform_int_distribution<int>(0, 1)(rng)));
            s.push_back(char(std::uniform_int_distribution<int>(0xB8, 0xBF)(rng)));
            s.push_back(char(std::uniform_int_distribution<int>(0x80, 0xBF)(rng)));
        } else {
            s.push_back(punc[std::uniform_int_distribution<int>(
                0, (int)sizeof(punc) - 2)(rng)]);
        }
    }
    s.resize(n);
    return s;
}

// 命中密集文本：约每 10 字节一个命中（用高频短词填充）
static std::string make_dense_text(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::string s;
    s.reserve(n);
    static const char tok[] = "abcde";
    while (s.size() < n) {
        int wlen = std::uniform_int_distribution<int>(2, 5)(rng);
        for (int k = 0; k < wlen && s.size() < n; ++k)
            s.push_back(tok[std::uniform_int_distribution<int>(0, 4)(rng)]);
        int gap = std::uniform_int_distribution<int>(3, 8)(rng);
        for (int k = 0; k < gap && s.size() < n; ++k)
            s.push_back('z'); // 分隔符，z 不参与短词
    }
    s.resize(n);
    return s;
}

template <class F> static double time_ms(F&& f) {
    auto t0 = clock_::now();
    f();
    return std::chrono::duration<double, std::milli>(clock_::now() - t0).count();
}

int main() {
    const size_t DICT_N = 50000;
    auto entries = make_dict(DICT_N, 1);
    size_t raw = 0;
    for (auto& e : entries) raw += e.word.size();
    std::printf("字典: %zu 条, 原始 %zu 字节 (%.1f KB)\n", entries.size(), raw,
                raw / 1024.0);

    // ---- 载入耗时与常驻内存 ----
    auto t0 = clock_::now();
    Scanner sc(std::move(entries));
    double load_ms = std::chrono::duration<double, std::milli>(clock_::now() - t0).count();
    size_t resident = sc.resident_bytes();
    std::printf("载入耗时: %.2f ms (上限 400)\n", load_ms);
    std::printf("常驻内存: %zu 字节, 为原始的 %.1f 倍 (上限 100)\n", resident,
                double(resident) / raw);

    // ---- 普通网页文本吞吐（单线程，16MB 总量分块）----
    const size_t CHUNK = 1 << 20;
    std::string web = make_web_text(CHUNK, 7);
    // 预热
    for (int i = 0; i < 3; ++i) sc.scan(web);
    constexpr int WEB_ITERS = 16;
    double web_sec = time_ms([&] {
        for (int i = 0; i < WEB_ITERS; ++i) sc.scan(web);
    }) / 1000.0;
    double web_mbps = mb_per_s(double(CHUNK) * WEB_ITERS, web_sec);
    std::printf("普通文本吞吐: %.1f MB/s (下限 150)\n", web_mbps);

    // ---- 命中密集文本吞吐 ----
    std::string dense = make_dense_text(CHUNK, 11);
    auto dh = sc.scan(dense);
    double density = double(dh.hits.size()) / (CHUNK / 10.0);
    for (int i = 0; i < 2; ++i) sc.scan(dense);
    constexpr int DENSE_ITERS = 8;
    double dense_sec = time_ms([&] {
        for (int i = 0; i < DENSE_ITERS; ++i) sc.scan(dense);
    }) / 1000.0;
    double dense_mbps = mb_per_s(double(CHUNK) * DENSE_ITERS, dense_sec);
    std::printf("密集文本: %zu 命中/MB (密度系数 %.2f), 吞吐 %.1f MB/s (下限 50)\n",
                dh.hits.size(), density, dense_mbps);

    // ---- 200 字节短评论 p99 延迟 ----
    std::string comment = make_web_text(200, 99);
    constexpr int SHORT_N = 200000;
    std::vector<double> us;
    us.reserve(SHORT_N);
    uint64_t sink = 0;
    for (int i = 0; i < SHORT_N; ++i) {
        auto a = clock_::now();
        auto r = sc.scan(comment);
        auto b = clock_::now();
        us.push_back(std::chrono::duration<double, std::micro>(b - a).count());
        sink += r.hits.size();
    }
    std::sort(us.begin(), us.end());
    std::printf("200B 短评论: 中位 %.2f us, p99 %.2f us (上限 10)\n",
                us[SHORT_N / 2], us[(SHORT_N * 99) / 100]);

    // ---- 空/超短文本 p99 ----
    std::string tiny = "ab";
    constexpr int TINY_N = 200000;
    std::vector<double> tu;
    tu.reserve(TINY_N);
    for (int i = 0; i < TINY_N; ++i) {
        auto a = clock_::now();
        auto r = sc.scan(tiny);
        auto b = clock_::now();
        tu.push_back(std::chrono::duration<double, std::micro>(b - a).count());
        sink += r.hits.size();
    }
    std::sort(tu.begin(), tu.end());
    std::printf("超短文本: p99 %.3f us (上限 1), 最慢 %.3f us\n",
                tu[(TINY_N * 99) / 100], tu.back());

    // ---- 多线程扩展度（16 线程共享同一词库）----
    const int T = 16;
    auto one_thread_mbps = [&](int iters) {
        double sec = time_ms([&] {
            for (int i = 0; i < iters; ++i) sc.scan(web);
        }) / 1000.0;
        return mb_per_s(double(CHUNK) * iters, sec);
    };
    double single = one_thread_mbps(WEB_ITERS);
    std::vector<std::thread> pool;
    std::vector<double> per(T);
    const int PER_ITERS = WEB_ITERS;
    auto tstart = clock_::now();
    for (int t = 0; t < T; ++t)
        pool.emplace_back([&, t] {
            auto a = clock_::now();
            for (int i = 0; i < PER_ITERS; ++i) sc.scan(web);
            double sec = std::chrono::duration<double>(clock_::now() - a).count();
            per[t] = mb_per_s(double(CHUNK) * PER_ITERS, sec);
        });
    for (auto& th : pool) th.join();
    double wall = std::chrono::duration<double>(clock_::now() - tstart).count();
    double total_mbps = mb_per_s(double(CHUNK) * PER_ITERS * T, wall);
    double worst_ratio = *std::min_element(per.begin(), per.end()) / single;
    std::printf("16 线程: 单线程 %.0f MB/s, 总吞吐 %.0f MB/s (加速 %.1fx, 下限 10), "
                "最差单线程保持 %.0f%% (下限 80%%)\n",
                single, total_mbps, total_mbps / single, worst_ratio * 100);

    // ---- 热更新：扫描与替换并发，短文本 p99 ----
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> gens_seen{0};
    std::thread reloader([&] {
        auto base = make_dict(DICT_N, 3);
        while (!stop.load()) {
            sc.replace(base); // 同尺寸反复替换
        }
    });
    std::vector<double> ru;
    ru.reserve(SHORT_N);
    for (int i = 0; i < SHORT_N; ++i) {
        auto a = clock_::now();
        auto r = sc.scan(comment);
        auto b = clock_::now();
        ru.push_back(std::chrono::duration<double, std::micro>(b - a).count());
        gens_seen += r.generation;
    }
    stop = true;
    reloader.join();
    std::sort(ru.begin(), ru.end());
    std::printf("热更新期 200B: p99 %.2f us (上限 30)\n", ru[(SHORT_N * 99) / 100]);

    // ---- 极端 a^N：1MB，词库 aa..a*32，命中约 3250 万 ----
    std::vector<Entry> adict;
    for (int L = 2; L <= 32; ++L) adict.push_back({std::string(L, 'a'), false});
    Scanner asc(std::move(adict));
    std::string million(1 << 20, 'a');
    auto full = asc.scan(million);
    uint64_t expect = 0;
    for (int L = 2; L <= 32; ++L) expect += (million.size() - L + 1);
    std::printf("a^1M: 命中 %zu (期望 %llu)\n", full.hits.size(),
                (unsigned long long)expect);

    double full_ms = time_ms([&] { asc.scan(million); });
    auto limited = asc.scan(million, 1000);
    double lim_ms = time_ms([&] { asc.scan(million, 1000); });
    std::printf("a^1M 耗时: 无上限 %.2f ms, limit=1000 %.2f ms (要求后者 <= 前者一半), "
                "截断=%d 返回=%zu\n",
                full_ms, lim_ms, (int)limited.truncated, limited.hits.size());

    std::printf("(sink=%llu)\n", (unsigned long long)sink);
    return 0;
}
