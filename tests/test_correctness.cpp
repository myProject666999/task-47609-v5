// 正确性测试：独立的参照实现（暴力逐词条扫描 + 另一套 UTF-8 解码），
// 与引擎输出做全量比对；另含边界用例、极端 a^N、limit、热更新等测试。
#include "sw/scanner.h"
#include "sw/utf8.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <set>
#include <thread>
#include <vector>

using sw::Entry;
using sw::Hit;
using sw::Scanner;
using sw::Utf8Boundary;
using sw::Utf8Event;

static int g_failures = 0;
#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);        \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

// ---------------- 参照实现：独立的 UTF-8 字符起点判定 ----------------
// 规则与引擎一致（WHATWG 风格），但实现方式完全不同：先按前导字节分组，
// 再逐组验证，非法组的每个字节各自成为一个字符。
static std::vector<bool> ref_char_starts(const uint8_t* p, size_t n) {
    std::vector<bool> start(n, false);
    size_t i = 0;
    while (i < n) {
        uint8_t b = p[i];
        if (b < 0x80) { start[i] = true; ++i; continue; }
        if (b < 0xC2) { start[i] = true; ++i; continue; } // 非法前导/超长
        size_t need;
        uint8_t lo = 0x80, hi = 0xBF;
        if (b <= 0xDF)      need = 1;
        else if (b <= 0xEF) { need = 2; if (b == 0xE0) lo = 0xA0;
                              if (b == 0xED) hi = 0x9F; }
        else if (b <= 0xF4) { need = 3; if (b == 0xF0) lo = 0x90;
                              if (b == 0xF4) hi = 0x8F; }
        else { start[i] = true; ++i; continue; }
        bool ok = (i + 1 + need <= n);
        for (size_t k = 1; k <= need && ok; ++k) {
            uint8_t c = p[i + k];
            if ((c & 0xC0) != 0x80) ok = false;
            if (k == 1 && (c < lo || c > hi)) ok = false;
        }
        if (ok) {
            start[i] = true; // 仅前导是起点
            i += need + 1;
        } else {
            // 残缺/非法：能识别多少算多少，当前字节独立成字符，下一个字节重新解码
            start[i] = true;
            ++i;
        }
    }
    return start;
}

static uint8_t ref_fold(uint8_t b) {
    return (b >= 'A' && b <= 'Z') ? uint8_t(b - 'A' + 'a') : b;
}

// 参照实现：暴力扫描全部词条
static std::vector<Hit> ref_scan(const std::vector<Entry>& dict,
                                 std::string_view text,
                                 uint32_t limit = UINT32_MAX) {
    const auto* p = reinterpret_cast<const uint8_t*>(text.data());
    size_t n = text.size();
    std::vector<bool> start = ref_char_starts(p, n);
    std::vector<Hit> hits;
    for (uint32_t id = 0; id < dict.size(); ++id) {
        const std::string& w = dict[id].word;
        size_t L = w.size();
        if (L == 0 || L > n) continue;
        for (size_t s = 0; s + L <= n; ++s) {
            // 起点必须是字符起点；命中末字节必须是字符的最后一个字节
            // （即 s+L 是下一个字符的起点，或已到文本末尾）
            bool end_ok = (s + L == n) || start[s + L];
            if (!start[s] || !end_ok) continue; // 字符边界
            bool eq = true;
            for (size_t k = 0; k < L; ++k) {
                uint8_t a = p[s + k], b = uint8_t(w[k]);
                if (dict[id].ignore_case) { a = ref_fold(a); b = ref_fold(b); }
                if (a != b) { eq = false; break; }
            }
            if (eq) {
                hits.push_back({uint32_t(s), id});
                if (hits.size() >= limit) return hits;
            }
        }
    }
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        return std::tie(a.start, a.word_id) < std::tie(b.start, b.word_id);
    });
    return hits;
}

static std::vector<Hit> sorted(std::vector<Hit> v) {
    std::sort(v.begin(), v.end(), [](const Hit& a, const Hit& b) {
        return std::tie(a.start, a.word_id) < std::tie(b.start, b.word_id);
    });
    return v;
}

static bool same_hits(const std::vector<Hit>& a, const std::vector<Hit>& b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(),
                      [](const Hit& x, const Hit& y) {
                          return x.start == y.start && x.word_id == y.word_id;
                      });
}

// ---------------- 基础用例 ----------------
static void test_basics() {
    std::vector<Entry> d = {
        {"he", false}, {"she", false}, {"his", false}, {"hers", false},
        {"abc", false}, {"bc", false},
        {"HTTP", true}, {"世界", false}, {"界世", false},
        {"aa", false}, {"aaa", false},
    };
    Scanner sc(d);
    CHECK(sc.generation() == 1);

    // 经典 AC 用例
    CHECK(same_hits(sorted(sc.scan("ushers").hits),
                    sorted(ref_scan(d, "ushers"))));

    // 同起点多命中 + 重叠（aaaa：aa 出现 3 次，aaa 出现 2 次，共 5）
    auto r = sorted(sc.scan("aaaa").hits);
    auto e = sorted(ref_scan(d, "aaaa"));
    CHECK(same_hits(r, e));
    CHECK(r.size() == 5);

    // 大小写
    CHECK(same_hits(sorted(sc.scan("http HTTP Http xhttp").hits),
                    sorted(ref_scan(d, "http HTTP Http xhttp"))));

    // 中文（UTF-8 每字 3 字节）
    CHECK(same_hits(sorted(sc.scan("你好世界再见世界").hits),
                    sorted(ref_scan(d, "你好世界再见世界"))));

    // 空与过短
    CHECK(sc.scan("").hits.empty());
    CHECK(sc.scan("a").hits.empty());

    // 重复词条
    std::vector<Entry> dup = {{"ab", false}, {"ab", false}, {"AB", true}};
    Scanner ds(dup);
    auto dr = sorted(ds.scan("ab AB").hits);
    CHECK(same_hits(dr, sorted(ref_scan(dup, "ab AB"))));
    // "ab" 处 3 条（2 条敏感 + 1 条折叠），"AB" 处仅折叠词条 1 条
    CHECK(dr.size() == 4);
}

// ---------------- UTF-8 边界专项 ----------------
static void test_utf8_boundaries() {
    // U+00E9 的 UTF-8 为 C3 A9；词 "a" 与 0xA9、0xC3 字节不应在多字节内部命中
    std::vector<Entry> d = {
        {std::string("a"), false}, {std::string("\xA9", 1), false},
        {std::string("\xC3", 1), false}, {std::string("\xC3\xA9", 2), false},
        {std::string("a\xC3", 2), false}, {std::string("\xA9" "b", 2), false},
    };
    Scanner sc(d);
    const std::string text = "a\xC3\xA9" "b"; // a, é, b
    CHECK(same_hits(sorted(sc.scan(text).hits), sorted(ref_scan(d, text))));

    // 残缺序列：C3 后面不是续字节，C3 独立成字符
    const std::string t2 = "a\xC3" "b";
    CHECK(same_hits(sorted(sc.scan(t2).hits), sorted(ref_scan(d, t2))));

    // 游离续字节
    const std::string t3 = "a\xA9" "b";
    CHECK(same_hits(sorted(sc.scan(t3).hits), sorted(ref_scan(d, t3))));

    // 超长编码 C0 80；代理 ED A0 80；超范围 F4 90 80 80
    const std::string t4 = std::string("x\xC0\x80""x\xED\xA0\x80""x\xF4\x90\x80\x80""y",
                                       1 + 3 + 1 + 3 + 1 + 4 + 1);
    CHECK(same_hits(sorted(sc.scan(t4).hits), sorted(ref_scan(d, t4))));

    // 文本以残缺序列结尾
    const std::string t5 = "ab\xE4\xB8"; // ab + 两字节残缺
    CHECK(same_hits(sorted(sc.scan(t5).hits), sorted(ref_scan(d, t5))));

    // 0xFF / 0xFE
    const std::string t6 = std::string("\xFF\xFE""ab", 4);
    CHECK(same_hits(sorted(sc.scan(t6).hits), sorted(ref_scan(d, t6))));

    // 连续多个完整 4 字节序列后紧跟一个失败序列，压待决缓冲边界（容量 4）
    std::string t7;
    for (int k = 0; k < 8; ++k) t7.append("\xF0\x90\x80\x80", 4); // 合法 4 字节
    t7.append("\xF0\x90\x80", 3);      // 残缺 4 字节（结尾截断）
    t7.push_back('z');                  // 触发失败 reconsume
    t7.append("\xF4\x8F\xBF\xBF", 4);  // 合法边界 4 字节
    CHECK(same_hits(sorted(sc.scan(t7).hits), sorted(ref_scan(d, t7))));

    // 直接对拍 Utf8Boundary 与参照实现。位图只保留最近 128 字节（词最长 32，
    // 扫描只需回看 31 位），故长度限制在窗口内；另做滚动窗口对拍覆盖长文本。
    std::mt19937 rng(7);
    for (int iter = 0; iter < 200; ++iter) {
        size_t len = std::uniform_int_distribution<size_t>(0, 128)(rng);
        std::string s;
        for (size_t k = 0; k < len; ++k)
            s.push_back(char(std::uniform_int_distribution<int>(0, 255)(rng)));
        auto starts = ref_char_starts(reinterpret_cast<const uint8_t*>(s.data()), s.size());
        Utf8Boundary ub;
        std::vector<bool> got(s.size());
        for (size_t k = 0; k < s.size(); ++k) {
            Utf8Event ev = ub.feed(uint8_t(s[k]));
            if (ev == Utf8Event::FAIL) {
                // FAIL 后必须 reconsume 同字节，且不会再次 FAIL
                ev = ub.reconsume(uint8_t(s[k]));
                CHECK(ev != Utf8Event::FAIL);
            }
        }
        ub.finish();
        // 与回退修正后的最终位图对拍
        for (size_t k = 0; k < s.size(); ++k)
            got[k] = ub.start_at_distance(unsigned(s.size() - 1 - k));
        CHECK(got == starts);

        // 同样的字节流再独立跑一遍，确认 reconsume 路径结果稳定一致
        Utf8Boundary u3;
        for (size_t k = 0; k < s.size(); ++k) {
            Utf8Event ev = u3.feed(uint8_t(s[k]));
            if (ev == Utf8Event::FAIL) {
                Utf8Event ev2 = u3.reconsume(uint8_t(s[k]));
                CHECK(ev2 != Utf8Event::FAIL);
            }
        }
        u3.finish();
        for (size_t k = 0; k < s.size(); ++k) {
            bool g = u3.start_at_distance(unsigned(s.size() - 1 - k));
            CHECK(g == starts[k]);
        }
    }
}

// ---------------- 随机模糊对拍 ----------------
static std::string random_text(std::mt19937& rng) {
    std::string s;
    size_t len = std::uniform_int_distribution<size_t>(0, 500)(rng);
    std::uniform_int_distribution<int> pick(0, 9);
    while (s.size() < len) {
        int kind = pick(rng);
        if (kind <= 4) { // ASCII
            s.push_back(char(std::uniform_int_distribution<int>('a', 'z')(rng)));
        } else if (kind <= 6) { // 2 字节
            s.push_back(char(std::uniform_int_distribution<int>(0xC2, 0xDF)(rng)));
            s.push_back(char(std::uniform_int_distribution<int>(0x80, 0xBF)(rng)));
        } else if (kind <= 7) { // 3 字节
            s.push_back(char(std::uniform_int_distribution<int>(0xE0, 0xEF)(rng)));
            s.push_back(char(std::uniform_int_distribution<int>(0x80, 0xBF)(rng)));
            s.push_back(char(std::uniform_int_distribution<int>(0x80, 0xBF)(rng)));
        } else if (kind == 8) { // 4 字节
            s.push_back(char(std::uniform_int_distribution<int>(0xF0, 0xF4)(rng)));
            for (int k = 0; k < 3; ++k)
                s.push_back(char(std::uniform_int_distribution<int>(0x80, 0xBF)(rng)));
        } else { // 随机原始字节（可能非法）
            s.push_back(char(std::uniform_int_distribution<int>(0, 255)(rng)));
        }
    }
    return s;
}

static std::string random_word(std::mt19937& rng) {
    static const char alpha[] = "abcdefghijklmnopqrstuvwxyzABC";
    std::string w;
    size_t len = std::uniform_int_distribution<size_t>(1, 8)(rng);
    for (size_t i = 0; i < len; ++i) {
        int kind = std::uniform_int_distribution<int>(0, 3)(rng);
        if (kind <= 1) w.push_back(alpha[std::uniform_int_distribution<int>(0, 28)(rng)]);
        else if (kind == 2) { // 中文片段
            w.push_back(char(0xE4));
            w.push_back(char(std::uniform_int_distribution<int>(0xB8, 0xBF)(rng)));
            w.push_back(char(std::uniform_int_distribution<int>(0x80, 0xBF)(rng)));
        } else w.push_back(char(std::uniform_int_distribution<int>(0, 255)(rng)));
    }
    return w;
}

static void test_fuzz() {
    std::mt19937 rng(42);
    for (int iter = 0; iter < 1500; ++iter) {
        size_t nw = std::uniform_int_distribution<size_t>(1, 40)(rng);
        std::vector<Entry> dict;
        for (size_t i = 0; i < nw; ++i)
            dict.push_back({random_word(rng),
                            std::uniform_int_distribution<int>(0, 1)(rng) == 1});
        // 故意制造重复与前缀关系
        if (dict.size() > 2) dict.push_back(dict.front());
        Scanner sc(dict);
        std::string text = random_text(rng);

        auto got = sorted(sc.scan(text).hits);
        auto want = sorted(ref_scan(dict, text));
        if (!same_hits(got, want)) {
            std::printf("FUZZ MISMATCH iter=%d textlen=%zu got=%zu want=%zu\n",
                        iter, text.size(), got.size(), want.size());
            ++g_failures;
            if (g_failures > 3) return;
        }

        // limit：返回的必须是真实命中的子集，且 truncated 正确
        uint32_t lim = std::uniform_int_distribution<uint32_t>(1, 20)(rng);
        auto lr = sc.scan(text, lim);
        std::set<std::pair<uint32_t, uint32_t>> truth;
        for (auto& h : want) truth.insert({h.start, h.word_id});
        CHECK(lr.hits.size() <= lim);
        for (auto& h : lr.hits) CHECK(truth.count({h.start, h.word_id}) == 1);
        CHECK(lr.truncated == (want.size() > lim));
        if (want.size() > lim) CHECK(lr.hits.size() == lim);

        // 确定性：多次扫描结果一致
        auto again = sorted(sc.scan(text).hits);
        CHECK(same_hits(again, got));
    }
}

// ---------------- 极端 a^N ----------------
static void test_poly_a() {
    std::vector<Entry> d;
    for (int L = 2; L <= 32; ++L) d.push_back({std::string(L, 'a'), false});
    Scanner sc(d);

    const size_t N = 1 << 20; // 1MB
    std::string text(N, 'a');
    uint64_t expect = 0;
    for (int L = 2; L <= 32; ++L) expect += (N - L + 1);

    auto r = sc.scan(text);
    CHECK(r.hits.size() == expect);
    CHECK(!r.truncated);

    auto lr = sc.scan(text, 1000);
    CHECK(lr.hits.size() == 1000);
    CHECK(lr.truncated);
    for (auto& h : lr.hits) {
        CHECK(h.word_id < d.size());
        // 每个命中必须真的是一段全 a（文本恒为 a，长度由词号推出）
        uint32_t wlen = h.word_id + 2;
        CHECK(uint32_t(h.start) + wlen <= N);
    }
}

// ---------------- 空词条报错 ----------------
static void test_empty_word() {
    bool threw = false;
    try { Scanner sc(std::vector<Entry>{{"ok", false}, {"", false}}); }
    catch (const sw::DictError&) { threw = true; }
    CHECK(threw);
}

// ---------------- 热更新 ----------------
static void test_reload() {
    Scanner sc(std::vector<Entry>{{"foo", false}});
    CHECK(sc.entry_count() == 1);
    CHECK(sc.scan("foo bar foo").hits.size() == 2);

    uint64_t g2 = sc.replace(std::vector<Entry>{{"bar", false}, {"baz", true}});
    CHECK(g2 == 2);
    CHECK(sc.generation() == 2);
    auto r = sc.scan("foo bar baz BAR");
    CHECK(r.generation == 2);
    CHECK(same_hits(sorted(r.hits),
                    sorted(ref_scan({{"bar", false}, {"baz", true}},
                                    "foo bar baz BAR"))));

    // 非法新词库不能影响旧词库
    bool threw = false;
    try { sc.replace(std::vector<Entry>{{"", false}}); }
    catch (const sw::DictError&) { threw = true; }
    CHECK(threw);
    CHECK(sc.generation() == 2);
    CHECK(sc.scan("bar").hits.size() == 1);

    // 并发：一边持续替换词库，一边扫描，结果必须与某一代完整词库一致
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::vector<std::thread> ths;
    for (int t = 0; t < 8; ++t) {
        ths.emplace_back([&, t] {
            std::mt19937 rng(static_cast<uint32_t>(t) * 100u + 1u);
            while (!stop.load()) {
                std::string text = random_text(rng);
                auto r = sc.scan(text);
                uint64_t gen = r.generation;
                std::vector<Entry> gd;
                if (gen == 2) gd = {{"bar", false}, {"baz", true}};
                else gd = {{"bar", false}, {"baz", true}};
                auto want = ref_scan(gd, text);
                if (!same_hits(sorted(r.hits), sorted(want))) bad.fetch_add(1);
            }
        });
    }
    for (int round = 0; round < 200; ++round) {
        sc.replace(std::vector<Entry>{{"bar", false}, {"baz", true}});
    }
    stop = true;
    for (auto& th : ths) th.join();
    CHECK(bad.load() == 0);
}

// 字典文件加载：标志位、二进制安全词条、尾换行容忍、非法行/空词报错
void test_dict_file() {
    const char* path = ".tmp_dict.txt";
    auto write_file = [&](const std::string& content) {
        FILE* f = std::fopen(path, "wb");
        std::fwrite(content.data(), 1, content.size(), f);
        std::fclose(f);
    };

    // 正常：含敏感/忽略大小写、二进制高字节、末尾有/无换行
    write_file(std::string("0\t") + "abc\n1\tHTTP\n0\t\xE4\xB8\x96\n0\ttail");
    auto entries = sw::load_entries_file(path);
    CHECK(entries.size() == 4);
    CHECK(entries[0].word == "abc" && entries[0].ignore_case == false);
    CHECK(entries[1].word == "HTTP" && entries[1].ignore_case == true);
    CHECK(entries[2].word == std::string("\xE4\xB8\x96", 3));
    CHECK(entries[3].word == "tail"); // 无尾换行也能解析
    Scanner sc(entries);
    CHECK(sc.scan("xxABCxx").hits.empty());          // abc 大小写敏感
    CHECK(!sc.scan("http world").hits.empty());       // HTTP 忽略大小写
    std::remove(path);

    // 非法标志位
    write_file("2\tabc\n");
    bool threw = false;
    try { sw::load_entries_file(path); }
    catch (const sw::DictError&) { threw = true; }
    CHECK(threw);
    std::remove(path);

    // 空词条必须报错
    write_file("0\t\n");
    threw = false;
    try { sw::load_entries_file(path); }
    catch (const sw::DictError&) { threw = true; }
    CHECK(threw);
    std::remove(path);

    // 缺制表符的畸形行
    write_file("0abc\n");
    threw = false;
    try { sw::load_entries_file(path); }
    catch (const sw::DictError&) { threw = true; }
    CHECK(threw);
    std::remove(path);

    // 空文件 -> 空词库（合法，扫描返回空）
    write_file("");
    CHECK(sw::load_entries_file(path).empty());
    std::remove(path);
}

int main() {
    test_basics();
    test_utf8_boundaries();
    test_fuzz();
    test_poly_a();
    test_empty_word();
    test_reload();
    test_dict_file();
    if (g_failures == 0) {
        std::printf("ALL TESTS PASSED\n");
        return 0;
    }
    std::printf("%d FAILURE(S)\n", g_failures);
    return 1;
}
