#include "sw/automaton.h"

#include <algorithm>
#include <cstring>
#include <queue>
#include <stdexcept>

namespace sw {

namespace {

// 构建期 Arena Trie（SoA，全部预分配的连续数组，无逐节点堆分配）。
//   节点 u 的出边：head[u] 起经 edge_next 链遍历（下标 0 = 哨兵）。
//   节点 u 的输出：out_head[u] 起经 out_next 链遍历（0 = 哨兵）。
struct Trie {
    std::vector<uint32_t> head;       // 节点 -> 首条边
    std::vector<uint32_t> edge_next;  // 边 -> 同父下一条边
    std::vector<uint32_t> edge_child; // 边 -> 子节点
    std::vector<uint8_t> edge_byte;   // 边字节
    std::vector<uint32_t> depth;      // 节点深度
    std::vector<uint32_t> out_head;   // 节点 -> 首条输出
    std::vector<uint32_t> out_next;   // 输出链
    std::vector<uint32_t> out_id;     // word_id
    std::vector<uint32_t> out_len;    // 词长

    void init(size_t node_cap, size_t out_cap) {
        head.reserve(node_cap);
        depth.reserve(node_cap);
        out_head.reserve(node_cap);
        edge_next.reserve(node_cap);
        edge_child.reserve(node_cap);
        edge_byte.reserve(node_cap);
        out_next.reserve(out_cap);
        out_id.reserve(out_cap);
        out_len.reserve(out_cap);
        // 下标 0 哨兵
        head.push_back(0);
        depth.push_back(0);
        out_head.push_back(0);
        edge_next.push_back(0);
        edge_child.push_back(0);
        edge_byte.push_back(0);
        out_next.push_back(0);
        out_id.push_back(0);
        out_len.push_back(0);
    }

    uint32_t find_edge(uint32_t u, uint8_t b) const {
        for (uint32_t e = head[u]; e != 0; e = edge_next[e])
            if (edge_byte[e] == b) return e;
        return 0;
    }

    uint32_t get_or_add_child(uint32_t u, uint8_t b) {
        if (uint32_t e = find_edge(u, b)) return edge_child[e];
        uint32_t child = static_cast<uint32_t>(head.size());
        head.push_back(0);
        depth.push_back(depth[u] + 1);
        out_head.push_back(0);
        uint32_t ne = static_cast<uint32_t>(edge_next.size());
        edge_next.push_back(head[u]);
        edge_child.push_back(child);
        edge_byte.push_back(b);
        head[u] = ne;
        return child;
    }

    void add_output(uint32_t node, uint32_t word_id, uint32_t len) {
        uint32_t idx = static_cast<uint32_t>(out_id.size());
        out_next.push_back(out_head[node]);
        out_id.push_back(word_id);
        out_len.push_back(len);
        out_head[node] = idx;
    }
};

} // namespace

Automaton::Automaton(const std::vector<AcWord>& words) {
    output_.push_back({0, 0, 0});          // 输出下标 0 = 哨兵
    extra_.push_back({0xFF, {0, 0, 0}, 0}); // 溢出区下标 0 = 哨兵
    nodes_.push_back(Node{});              // 根
    if (words.empty()) return;

    size_t est = 0;
    for (const auto& w : words) est += w.word.size();
    size_t node_cap = est + words.size() + 16;

    Trie t;
    t.init(node_cap, words.size() + 1);

    // 1. Trie
    for (const auto& w : words) {
        uint32_t cur = ROOT;
        for (uint8_t c : w.word)
            cur = t.get_or_add_child(cur, c);
        t.add_output(cur, w.word_id, static_cast<uint32_t>(w.word.size()));
    }

    const uint32_t node_count = static_cast<uint32_t>(t.head.size());

    // fail / dict（预分配、零初始化，一次性触碰）
    std::vector<uint32_t> fail;
    fail.assign(node_count, 0);
    std::vector<uint32_t> dict;
    dict.assign(node_count, 0);

    // 2. BFS 求 fail / dict_suffix。trie 是一棵树，每个节点有唯一父节点，
    //    沿树边的 BFS 中每个节点恰好入队一次，无需 visited。
    //    用预分配数组作队列，避免 std::queue 的分块分配。
    std::vector<uint32_t> bfs;
    bfs.reserve(node_count);
    bfs.push_back(ROOT);
    size_t qhead = 1; // bfs[0]=ROOT 已在下方初始化其直接子节点，跳过对根的处理
    for (uint32_t e = t.head[ROOT]; e != 0; e = t.edge_next[e]) {
        uint32_t child = t.edge_child[e];
        fail[child] = ROOT;
        bfs.push_back(child);
    }
    while (qhead < bfs.size()) {
        uint32_t u = bfs[qhead++];
        for (uint32_t e = t.head[u]; e != 0; e = t.edge_next[e]) {
            uint8_t byte = t.edge_byte[e];
            uint32_t v = t.edge_child[e];
            uint32_t f = fail[u];
            uint32_t fe = t.find_edge(f, byte);
            while (f != ROOT && fe == 0) {
                f = fail[f];
                fe = t.find_edge(f, byte);
            }
            uint32_t to = fe == 0 ? ROOT : t.edge_child[fe];
            fail[v] = (fe == 0 || to == v) ? ROOT : to;
            uint32_t fs = fail[v];
            dict[v] = (t.out_head[fs] != 0) ? fs : dict[fs];
            bfs.push_back(v);
        }
    }

    // 重编号映射（BFS 顺序 -> 紧凑 id）
    std::vector<uint32_t> remap(node_count, 0);
    for (uint32_t r = 0; r < bfs.size(); ++r) remap[bfs[r]] = r;

    // 3. 先求每个（BFS 编号后）节点“自身或 fail 输出祖先链上是否有输出”，
    //    供冷路径的 has_out_ 位图使用。dict 祖先 BFS id 严格更小，可递增推导。
    std::vector<uint8_t> node_has_out(node_count, 0);
    for (uint32_t r = 0; r < bfs.size(); ++r) {
        uint32_t u = bfs[r];
        bool own = t.out_head[u] != 0;
        bool anc = dict[u] != 0 && node_has_out[remap[dict[u]]] != 0;
        node_has_out[r] = (own || anc) ? 1 : 0;
    }

    // 4. 热表增量构建。热节点（深度 <= HOT_DEPTH）是 BFS 连续前缀，其 fail
    //    必为更浅热节点，故热行 = fail 行拷贝后覆盖真实出边。
    hot_count_ = 0;
    for (uint32_t r = 0; r < bfs.size(); ++r) {
        if (t.depth[bfs[r]] <= HOT_DEPTH) hot_count_ = r + 1;
        else break;
    }
    hot_table_.assign(static_cast<size_t>(hot_count_) * 256, 0);
    auto put_hot = [&](uint32_t row, uint8_t b, uint32_t child) {
        if (child >= 0xFFFF)
            throw std::runtime_error("hot table exceeds uint16 range");
        hot_table_[static_cast<size_t>(row) * 256 + b] =
            static_cast<uint16_t>(child);
    };
    for (uint32_t e = t.head[ROOT]; e != 0; e = t.edge_next[e])
        put_hot(0, t.edge_byte[e], remap[t.edge_child[e]]);
    for (uint32_t r = 1; r < hot_count_; ++r) {
        uint32_t u = bfs[r];
        uint16_t* row = &hot_table_[static_cast<size_t>(r) * 256];
        const uint16_t* fail_row =
            &hot_table_[static_cast<size_t>(remap[fail[u]]) * 256];
        std::memcpy(row, fail_row, 256 * sizeof(uint16_t));
        for (uint32_t e = t.head[u]; e != 0; e = t.edge_next[e])
            put_hot(r, t.edge_byte[e], remap[t.edge_child[e]]);
    }

    // 4. 输出段（按重编号节点顺序），同节点多输出串成一段
    std::vector<uint32_t> out_head(node_count, 0);
    uint32_t id_buf[16];
    uint32_t len_buf[16];
    for (uint32_t r = 0; r < bfs.size(); ++r) {
        uint32_t u = bfs[r];
        if (t.out_head[u] == 0) continue;
        unsigned cnt = 0;
        for (uint32_t oi = t.out_head[u]; oi != 0; oi = t.out_next[oi]) {
            if (cnt < 16) {
                id_buf[cnt] = t.out_id[oi];
                len_buf[cnt] = t.out_len[oi];
            }
            ++cnt;
        }
        uint32_t first = static_cast<uint32_t>(output_.size());
        out_head[r] = first;
        if (cnt <= 16) {
            for (unsigned k = cnt; k-- > 0;)
                output_.push_back(
                    {id_buf[k], len_buf[k],
                     k > 0 ? static_cast<uint32_t>(output_.size()) + 1 : 0});
        } else {
            std::vector<uint32_t> big;
            big.reserve(cnt);
            for (uint32_t oi = t.out_head[u]; oi != 0; oi = t.out_next[oi])
                big.push_back(t.out_id[oi]);
            for (unsigned k = 0; k < cnt; ++k)
                output_.push_back(
                    {big[cnt - 1 - k], t.out_len[0],
                     k + 1 < cnt ? static_cast<uint32_t>(output_.size()) + 1 : 0});
        }
    }

    // 5. 压缩节点（BFS 顺序）：内联首边 + 溢出区
    nodes_.reserve(node_count);
    nodes_.clear();
    std::pair<uint8_t, uint32_t> ebuf[16];
    for (uint32_t r = 0; r < bfs.size(); ++r) {
        uint32_t u = bfs[r];
        Node n{};
        n.fail = remap[fail[u]];
        n.dict = dict[u] == 0 ? 0 : remap[dict[u]];
        n.out = out_head[r];
        unsigned ec = 0;
        for (uint32_t e = t.head[u]; e != 0; e = t.edge_next[e]) ++ec;
        if (ec <= 16) {
            unsigned k = 0;
            for (uint32_t e = t.head[u]; e != 0 && k < ec;
                 e = t.edge_next[e], ++k)
                ebuf[k] = {t.edge_byte[e], t.edge_child[e]};
            std::sort(ebuf, ebuf + ec,
                      [](const auto& x, const auto& y) {
                          return x.first < y.first;
                      });
        } else {
            std::vector<std::pair<uint8_t, uint32_t>> es;
            es.reserve(ec);
            for (uint32_t e = t.head[u]; e != 0; e = t.edge_next[e])
                es.emplace_back(t.edge_byte[e], t.edge_child[e]);
            std::sort(es.begin(), es.end());
            n.spill = static_cast<uint32_t>(extra_.size());
            for (unsigned k = 1; k < es.size(); ++k)
                extra_.push_back(
                    {es[k].first, {0, 0, 0}, remap[es[k].second]});
            extra_.push_back({0xFF, {0, 0, 0}, 0});
            n.in_byte = es[0].first;
            n.in_child = remap[es[0].second];
            nodes_.push_back(n);
            continue;
        }
        if (ec != 0) {
            n.in_byte = ebuf[0].first;
            n.in_child = remap[ebuf[0].second];
            if (ec > 1) {
                n.spill = static_cast<uint32_t>(extra_.size());
                for (unsigned k = 1; k < ec; ++k)
                    extra_.push_back(
                        {ebuf[k].first, {0, 0, 0}, remap[ebuf[k].second]});
                extra_.push_back({0xFF, {0, 0, 0}, 0});
            }
        } else {
            n.in_byte = 0xFF;
        }
        nodes_.push_back(n);
    }

    // root_next_ 取热表根行（冷状态沿 fail 链回根时使用）
    for (int k = 0; k < 256; ++k) root_next_[k] = hot_table_[k];

    // 7. has_out_ 位图（冷路径用）：直接由 node_has_out 打包，
    //    节点 BFS id 与 nodes_ 下标一致。
    has_out_.assign((nodes_.size() + 31) / 32, 0);
    for (uint32_t s = 0; s < node_count && s < nodes_.size(); ++s)
        if (node_has_out[s]) has_out_[s >> 5] |= (1u << (s & 31));
}

size_t Automaton::edge_count() const noexcept {
    size_t ec = 0;
    for (const auto& n : nodes_)
        if (n.in_byte != 0xFF) ++ec;
    for (const auto& x : extra_)
        if (x.byte != 0xFF) ++ec;
    return ec;
}

size_t Automaton::resident_bytes() const noexcept {
    return nodes_.size() * sizeof(Node) + extra_.size() * sizeof(Extra) +
           output_.size() * sizeof(Output) + has_out_.size() * sizeof(uint32_t) +
           hot_table_.size() * sizeof(uint16_t) + sizeof(root_next_);
}

} // namespace sw
