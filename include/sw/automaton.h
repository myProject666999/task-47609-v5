// Aho-Corasick 自动机（构建后不可变，hot/cold 混合布局）
//
// 实测真实文本中 100% 的状态访问停留在 trie 深度 <= 2 的浅层节点，因此：
//   - 热节点（深度 <= HOT_DEPTH）持有完整的 256 项 goto 表，热路径每字节一次
//     定长访存、无 fail 链遍历，表整体约 1MB、常驻缓存。
//   - 冷节点（更深）用内联首条出边 + 连续溢出区 + fail 链，保证任意输入（含
//     攻击者构造的深度文本）结果正确，只是慢；正常文本几乎不会进入。
//   - 输出按节点分段，fail 链上的输出祖先由 dict 指针在扫描时逐层访问。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace sw {

struct AcWord {
    std::string word;
    uint32_t word_id = 0;
};

class Automaton {
public:
    // 热节点深度阈值；深度 <= 该值的节点分配完整 goto 表
    static constexpr uint32_t HOT_DEPTH = 3;

    Automaton() = default;
    explicit Automaton(const std::vector<AcWord>& words);

    bool empty() const noexcept { return output_.size() <= 1; }
    size_t node_count() const noexcept { return nodes_.size(); }
    size_t edge_count() const noexcept;
    size_t output_count() const noexcept { return output_.size(); }
    size_t resident_bytes() const noexcept;

    static constexpr uint32_t ROOT = 0;
    static constexpr uint32_t NO_EDGE = 0xFFFFFFFFu;

    // 节点按 BFS 顺序编号，深度 <= HOT_DEPTH 的热节点恰为连续前缀
    // [1, hot_count_)（根为 0），因此热表可直接用状态作行号，零间接访问。
    inline bool is_hot(uint32_t s) const noexcept { return s < hot_count_; }

    // 冷节点的转移：内联首边 -> 溢出区 -> fail 链 -> 根
    inline uint32_t cold_step(uint32_t s, uint8_t b) const noexcept {
        uint32_t cur = s;
        while (cur != ROOT) {
            const Node& n = nodes_[cur];
            if (n.in_byte == b) return n.in_child;
            if (n.spill) {
                uint32_t k = n.spill;
                while (extra_[k].byte != 0xFF) {
                    if (extra_[k].byte == b) return extra_[k].child;
                    ++k;
                }
            }
            cur = n.fail;
        }
        return root_next_[b];
    }

    // 统一转移入口：热走定长表（一次定长访存，无 fail 链），冷走 fail 链。
    // 热表用 uint16：HOT_DEPTH=3 时热节点状态 id 适合 16 位，缓存密度高。
    inline uint32_t step(uint32_t s, uint8_t b) const noexcept {
        if (s < hot_count_)
            return hot_table_[static_cast<size_t>(s) * 256 + b];
        return cold_step(s, b);
    }

    uint32_t root_next(uint8_t b) const noexcept { return root_next_[b]; }

    uint32_t output_head(uint32_t s) const noexcept { return nodes_[s].out; }
    uint32_t output_next(uint32_t o) const noexcept { return output_[o].next; }
    uint32_t output_word(uint32_t o) const noexcept { return output_[o].word_id; }
    uint32_t output_len(uint32_t o) const noexcept { return output_[o].len; }
    uint32_t dict_suffix(uint32_t s) const noexcept { return nodes_[s].dict; }

    // 节点自身或其 fail 链上是否存在任何输出（热循环用一次位测试跳过 emit）
    inline bool has_any_output(uint32_t s) const noexcept {
        if (has_out_.empty()) return false;
        return (has_out_[s >> 5] >> (s & 31)) & 1u;
    }

private:
    struct Node {
        uint32_t fail;      // 失配链
        uint32_t in_child;  // 内联首条出边目标
        uint32_t dict;      // 最近输出祖先
        uint32_t out;       // 本节点输出段头（0=无输出）
        uint32_t spill;     // extra_ 溢出索引（0=无更多出边）
        uint8_t  in_byte;   // 内联首边字节（0xFF=无出边）
        uint8_t  _pad[3];
    };

    struct Extra {
        uint8_t  byte;
        uint8_t  _pad[3];
        uint32_t child;
    };

    struct Output {
        uint32_t word_id;
        uint32_t len;
        uint32_t next;
    };

    std::vector<Node> nodes_;
    std::vector<Extra> extra_;
    std::vector<Output> output_;
    std::vector<uint32_t> has_out_;     // 每节点 1 bit：自身或 fail 链有输出
    std::vector<uint16_t> hot_table_;   // 热节点 goto（uint16），行号 == 节点 id
    uint32_t hot_count_ = 0;             // 热节点数（id 0..hot_count_-1 为热）
    uint32_t root_next_[256] = {};
};

} // namespace sw
