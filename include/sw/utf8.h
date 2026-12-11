// UTF-8 边界跟踪器（事件驱动）
//
// 逐字节喂入，维护最近 128 个字节的“字符起点”位图（unsigned __int128），
// 并把每个字节分类为一个事件：
//   SINGLE  - 独立字符（ASCII、游离续字节、非法前导等），该字节本身即字符边界
//   OPEN    - 合法多字节序列的前导字节，序列尚未闭合
//   CONTINUE- 上述序列的合法续字节
//   CLOSE   - 序列的最后一个续字节，序列完整合法（OPEN..CLOSE 内部都不是字符边界）
//   FAIL    - 待闭合序列遇到非法续字节；已消费的续字节回退为独立字符，
//             当前字节未被消耗，调用方应把它当作新的前导重新解读（reconsume）
//
// WHATWG 风格：非法字节（含残缺序列、超长编码、代理项、超范围）各自单独成为
// 一个字符。128 字节窗口远大于最长词条（32）所需的回看距离（31）。
#pragma once

#include <cstdint>

namespace sw {

enum class Utf8Event : uint8_t {
    SINGLE = 0,
    OPEN,
    CONTINUE,
    CLOSE,
    FAIL,
};

class Utf8Boundary {
public:
    static constexpr unsigned WINDOW = 128;

    void reset() noexcept {
        mask_ = 0;
        need_ = initial_need_ = 0;
        lo_ = hi_ = 0;
        rolled_ = 0;
    }

    // 喂入一个字节并返回事件。返回 FAIL 表示待闭合序列失败，当前字节未被
    // 消耗，调用方必须调用 reconsume() 重新解读它。
    Utf8Event feed(uint8_t b) noexcept {
        mask_ = (mask_ << 1) | ONE; // bit0 先按“起点”置位

        if (need_ != 0) {
            bool cont = (b & 0xC0) == 0x80;
            // 范围约束只作用于第一个续字节（此时 need_ 仍等于 initial_need_）
            bool range_ok = (need_ == initial_need_) ? (b >= lo_ && b <= hi_) : true;
            if (cont && range_ok) {
                mask_ &= ~ONE; // 续字节不是字符起点
                if (--need_ == 0) return Utf8Event::CLOSE;
                return Utf8Event::CONTINUE;
            }
            // 失败：回退已消费续字节（入口左移后，它们位于 bit1..bitk），
            // 当前字节仍在 bit0，交给调用方 reconsume。
            rolled_ = rollback_after_shift();
            return Utf8Event::FAIL;
        }
        return classify_lead(b);
    }

    // FAIL 之后对同一个字节重新解读（位图中该字节已在 bit0）
    Utf8Event reconsume(uint8_t b) noexcept { return classify_lead(b); }

    // FAIL 时回退成独立字符的续字节数
    unsigned rolled_back() const noexcept { return rolled_; }

    // 文本结束时调用。若有残缺未闭合序列，其前导与已消费续字节各自回退为
    // 独立字符，返回回退的续字节数（0 表示无残缺）。
    unsigned finish() noexcept {
        if (need_ == 0) return 0;
        unsigned k = initial_need_ - need_; // 已消费续字节数
        // 无入口移位：最近消费的续字节在 bit0，最早的在 bit(k-1)
        for (unsigned i = 0; i < k; ++i) mask_ |= (ONE << i);
        need_ = initial_need_ = 0;
        return k;
    }

    // 距离当前字节 back（0=当前字节）的位置是否为字符起点
    bool start_at_distance(unsigned back) const noexcept {
        return (mask_ & (ONE << back)) != 0;
    }

private:
    // 把当前字节（已在 bit0）按前导/独立字符解读
    Utf8Event classify_lead(uint8_t b) noexcept {
        if (b < 0x80 || (b & 0xC0) == 0x80 || b < 0xC2) {
            // ASCII / 游离续字节 / 0xC0、0xC1：独立非法或单字节字符
            return Utf8Event::SINGLE;
        }
        if (b <= 0xDF) {
            need_ = 1;
            lo_ = 0x80; hi_ = 0xBF;
        } else if (b <= 0xEF) {
            need_ = 2;
            lo_ = (b == 0xE0) ? 0xA0 : 0x80; // E0 排除超长
            hi_ = (b == 0xED) ? 0x9F : 0xBF; // ED 排除代理项
        } else if (b <= 0xF4) {
            need_ = 3;
            lo_ = (b == 0xF0) ? 0x90 : 0x80; // F0 排除超长
            hi_ = (b == 0xF4) ? 0x8F : 0xBF; // F4 排除超 U+10FFFF
        } else {
            // 0xF5~0xFF：独立非法字符
            return Utf8Event::SINGLE;
        }
        initial_need_ = need_;
        return Utf8Event::OPEN;
    }

    // FAIL 回退：本函数在入口左移之后调用，已消费续字节位于 bit1..bitk
    unsigned rollback_after_shift() noexcept {
        unsigned k = initial_need_ - need_;
        for (unsigned i = 1; i <= k; ++i) mask_ |= (ONE << i);
        need_ = initial_need_ = 0;
        lo_ = hi_ = 0;
        return k;
    }

    static constexpr unsigned __int128 ONE = static_cast<unsigned __int128>(1u);

    unsigned __int128 mask_ = 0;
    unsigned need_ = 0;          // 还需多少续字节
    unsigned initial_need_ = 0;  // 序列起始时的 need_
    uint8_t lo_ = 0;             // 第一个续字节合法下界
    uint8_t hi_ = 0;             // 第一个续字节合法上界
    unsigned rolled_ = 0;        // 最近一次 FAIL 回退的续字节数
};

} // namespace sw
