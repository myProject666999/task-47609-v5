#include "sw/scanner.h"

#include "sw/automaton.h"
#include "sw/utf8.h"

#include <atomic>
#include <cstring>
#include <fstream>
#include <sstream>

namespace sw {

namespace {

// 一份不可变词库。构建完成后只读，可被任意线程共享。
// 文件局部定义；对外仅以 Scanner::DictData 的不透明 shared_ptr 暴露。
struct DictData {
    Automaton cs;           // 大小写敏感自动机（消费原始字节）
    Automaton ci;           // 忽略大小写自动机（消费 ASCII 折叠后的字节）
    std::vector<Entry> entries;
    size_t raw_bytes = 0;
    uint32_t min_len = 0;
    uint64_t generation = 0;

    size_t resident_bytes() const {
        return cs.resident_bytes() + ci.resident_bytes() +
               entries.capacity() * sizeof(Entry) + sizeof(DictData);
    }
};

uint8_t fold_ascii(uint8_t b) noexcept {
    return (b >= 'A' && b <= 'Z') ? static_cast<uint8_t>(b - 'A' + 'a') : b;
}

std::shared_ptr<DictData> build_dict(std::vector<Entry> entries, uint64_t gen) {
    for (const auto& e : entries) {
        if (e.word.empty())
            throw DictError("empty word is not allowed");
    }

    std::vector<AcWord> cs_words, ci_words;
    cs_words.reserve(entries.size());
    ci_words.reserve(entries.size());
    size_t raw = 0;
    uint32_t min_len = UINT32_MAX;

    for (uint32_t id = 0; id < entries.size(); ++id) {
        const auto& e = entries[id];
        raw += e.word.size();
        min_len = std::min<uint32_t>(min_len, static_cast<uint32_t>(e.word.size()));
        if (e.ignore_case) {
            AcWord w;
            w.word_id = id;
            w.word.resize(e.word.size());
            for (size_t i = 0; i < e.word.size(); ++i)
                w.word[i] = static_cast<char>(
                    fold_ascii(static_cast<uint8_t>(e.word[i])));
            ci_words.push_back(std::move(w));
        } else {
            cs_words.push_back({e.word, id});
        }
    }
    if (entries.empty()) min_len = 0;

    auto d = std::make_shared<DictData>();
    d->entries = std::move(entries);
    d->raw_bytes = raw;
    d->min_len = min_len;
    d->generation = gen;
    d->cs = Automaton(cs_words);
    d->ci = Automaton(ci_words);
    return d;
}

// 在给定字节位置回放两个自动机的全部输出（含 fail 链输出祖先），按字符边界过滤。
// has_cs/has_ci 由热表标志位（热状态）或 has_out 位图（冷状态）预先算出，
// 绝大多数状态无输出时直接跳过，零 dict 链访问。
inline void emit_both(const Automaton& cs, uint32_t st_cs, bool has_cs,
                      const Automaton& ci, uint32_t st_ci, bool has_ci,
                      uint32_t pos, const Utf8Boundary& utf, unsigned cur_back,
                      uint32_t limit, std::vector<Hit>& hits, bool& truncated) {
    if (has_cs) {
        for (uint32_t node = st_cs; node != 0; node = cs.dict_suffix(node)) {
            for (uint32_t o = cs.output_head(node); o != 0;
                 o = cs.output_next(o)) {
                uint32_t len = cs.output_len(o);
                if (!utf.start_at_distance(cur_back + len - 1)) continue;
                if (hits.size() >= limit) { truncated = true; return; }
                hits.push_back({pos + 1u - len, cs.output_word(o)});
            }
        }
    }
    if (has_ci) {
        for (uint32_t node = st_ci; node != 0; node = ci.dict_suffix(node)) {
            for (uint32_t o = ci.output_head(node); o != 0;
                 o = ci.output_next(o)) {
                uint32_t len = ci.output_len(o);
                if (!utf.start_at_distance(cur_back + len - 1)) continue;
                if (hits.size() >= limit) { truncated = true; return; }
                hits.push_back({pos + 1u - len, ci.output_word(o)});
            }
        }
    }
}

// 转移一步并同时得到“目标状态是否含输出（含 fail 输出祖先）”。
struct Step {
    uint32_t state;
    bool has_out;
};

inline Step advance_one(const Automaton& ac, uint32_t s, uint8_t b) {
    uint32_t ns = ac.step(s, b);
    return {ns, ac.has_any_output(ns)};
}

// 未闭合多字节序列期间缓存的自动机状态（最多 4 项，与文本长度无关）
struct Pending {
    uint32_t pos;
    uint32_t s_cs;
    uint32_t s_ci;
    bool h_cs;
    bool h_ci;
};

} // namespace

Scanner::Scanner() noexcept = default;
Scanner::~Scanner() = default;

Scanner::Scanner(std::vector<Entry> entries) {
    dict_ = build_dict(std::move(entries), 1);
}

uint64_t Scanner::replace(std::vector<Entry> entries) {
    uint64_t gen = generation() + 1;
    // 先在词库外构建完整新数据，构建期间进行中的扫描完全不受影响
    std::shared_ptr<void> next = build_dict(std::move(entries), gen);
    std::atomic_store_explicit(&dict_, std::move(next),
                               std::memory_order_release);
    return gen;
}

ScanResult Scanner::scan(std::string_view text, uint32_t limit) const {
    ScanResult res;
    auto holder = std::atomic_load_explicit(&dict_, std::memory_order_acquire);
    if (!holder) return res;
    const auto& d = *static_cast<const DictData*>(holder.get());
    res.generation = d.generation;

    const uint32_t n = static_cast<uint32_t>(text.size());
    if (n == 0 || limit == 0 || n < d.min_len) return res;

    const Automaton& cs = d.cs;
    const Automaton& ci = d.ci;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(text.data());

    uint32_t s_cs = Automaton::ROOT;
    uint32_t s_ci = Automaton::ROOT;
    bool h_cs = false;
    bool h_ci = false;
    Utf8Boundary utf;

    // 待决缓冲：保存“当前未闭合多字节序列”覆盖的位置。
    // 合法 UTF-8 序列最长 4 字节（前导 + 最多 3 续），FAIL 时先清空再 reconsume，
    // 因此任意时刻缓存项不超过 3（CLOSE 前），容量 4 足够，与文本长度无关。
    Pending pend[4];
    unsigned npend = 0;

    for (uint32_t i = 0; i < n; ++i) {
        uint8_t b = p[i];
        Utf8Event ev = utf.feed(b);

        if (ev == Utf8Event::FAIL) {
            // 序列失败：缓存位置回退为独立字符，逐位回放命中
            for (unsigned j = 0; j < npend; ++j) {
                emit_both(cs, pend[j].s_cs, pend[j].h_cs, ci, pend[j].s_ci,
                          pend[j].h_ci, pend[j].pos, utf, npend - j, limit,
                          res.hits, res.truncated);
                if (res.truncated) return res;
            }
            npend = 0;
            ev = utf.reconsume(b); // 当前字节重新解读
        }

        // 双自动机各推进一步，同时取得目标状态的输出标志（热路径零额外访存）
        uint8_t fb = fold_ascii(b);
        Step gcs = advance_one(cs, s_cs, b);
        Step gci = advance_one(ci, s_ci, fb);
        s_cs = gcs.state;
        h_cs = gcs.has_out;
        s_ci = gci.state;
        h_ci = gci.has_out;

        if (ev == Utf8Event::SINGLE) {
            emit_both(cs, s_cs, h_cs, ci, s_ci, h_ci, i, utf, 0, limit,
                      res.hits, res.truncated);
            if (res.truncated) return res;
        } else if (ev == Utf8Event::CLOSE) {
            // 合法完整序列：仅末字节是字符边界，内部缓存位置丢弃
            emit_both(cs, s_cs, h_cs, ci, s_ci, h_ci, i, utf, 0, limit,
                      res.hits, res.truncated);
            if (res.truncated) return res;
            npend = 0;
        } else {
            pend[npend++] = {i, s_cs, s_ci, h_cs, h_ci}; // OPEN/CONTINUE 待决
        }
    }

    // 文本结束：残缺序列的缓存位置回退为独立字符并回放
    utf.finish();
    for (unsigned j = 0; j < npend; ++j) {
        emit_both(cs, pend[j].s_cs, pend[j].h_cs, ci, pend[j].s_ci,
                  pend[j].h_ci, pend[j].pos, utf, npend - 1 - j, limit,
                  res.hits, res.truncated);
        if (res.truncated) return res;
    }
    return res;
}

uint64_t Scanner::generation() const noexcept {
    auto h = std::atomic_load_explicit(&dict_, std::memory_order_acquire);
    return h ? static_cast<const DictData*>(h.get())->generation : 0;
}

size_t Scanner::entry_count() const noexcept {
    auto h = std::atomic_load_explicit(&dict_, std::memory_order_acquire);
    return h ? static_cast<const DictData*>(h.get())->entries.size() : 0;
}

size_t Scanner::resident_bytes() const noexcept {
    auto h = std::atomic_load_explicit(&dict_, std::memory_order_acquire);
    return h ? static_cast<const DictData*>(h.get())->resident_bytes() : 0;
}

std::vector<Entry> load_entries_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw DictError("cannot open dictionary file: " + path);
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string data = ss.str();

    std::vector<Entry> out;
    size_t pos = 0;
    while (pos < data.size()) {
        size_t nl = data.find('\n', pos);
        size_t end = (nl == std::string::npos) ? data.size() : nl;
        // 容忍文件末尾的单个换行
        if (end == pos) {
            if (nl == std::string::npos || nl + 1 == data.size()) break;
            throw DictError("empty line in dictionary at entry " +
                            std::to_string(out.size()));
        }
        if ((data[pos] != '0' && data[pos] != '1') ||
            pos + 1 >= end || data[pos + 1] != '\t')
            throw DictError("malformed dictionary line at entry " +
                            std::to_string(out.size()));
        Entry e;
        e.ignore_case = (data[pos] == '1');
        e.word.assign(data.data() + pos + 2, end - (pos + 2));
        if (e.word.empty())
            throw DictError("empty word at entry " + std::to_string(out.size()));
        out.push_back(std::move(e));
        pos = (nl == std::string::npos) ? data.size() : nl + 1;
    }
    return out;
}

} // namespace sw
