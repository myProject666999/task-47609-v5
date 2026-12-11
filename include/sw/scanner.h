// 敏感词扫描引擎对外接口
//
// 语义见 README.md：找出词库中每条词在文本中的全部出现（含重叠、同起点多命中），
// 命中给出词条编号（载入顺序，从 0 开始）与起始字节位置。
#pragma once

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace sw {

// 词库载入错误（含空词条）
struct DictError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// 一条词库记录。word 为原始字节；ignore_case 为 true 时仅对 ASCII 英文字母
// A-Z/a-z 不区分大小写，其余字节（含 UTF-8 多字节字符）按字节严格匹配。
struct Entry {
    std::string word;
    bool ignore_case = false;
};

// 一次命中
struct Hit {
    uint32_t start;   // 起始字节偏移
    uint32_t word_id; // 词条编号 = 载入 vector 中的下标
};

// 一次扫描的结果
struct ScanResult {
    std::vector<Hit> hits;
    bool truncated = false;   // 因达到 limit 而提前停止
    uint64_t generation = 0;  // 本次扫描实际使用的词库代号
};

class Scanner {
public:
    // 空词库扫描器（任何扫描返回空结果）
    Scanner() noexcept;

    // 直接以词条构造；空词条抛 DictError
    explicit Scanner(std::vector<Entry> entries);

    ~Scanner();
    Scanner(const Scanner&) = delete;
    Scanner& operator=(const Scanner&) = delete;

    // 原子替换词库。构建过程对进行中的扫描不可见；发布后开始的扫描全部使用新词库，
    // 进行中的扫描继续使用旧词库并完整做完。返回新词库代号（首代为 1）。
    // 词条非法时抛 DictError，当前词库保持不变。
    uint64_t replace(std::vector<Entry> entries);

    // 扫描一段文本。limit 为本次最多返回的命中数（UINT32_MAX 表示不限）；
    // 达到上限时 truncated=true，返回的命中全部是真实命中。
    // 线程安全：可被任意线程并发调用，且可与 replace 并发。
    ScanResult scan(std::string_view text, uint32_t limit = UINT32_MAX) const;

    uint64_t generation() const noexcept;
    size_t entry_count() const noexcept;

    // 当前常驻词库的近似字节数（诊断/内存核对用）
    size_t resident_bytes() const noexcept;

private:
    // 不透明词库句柄，具体布局仅在 .cpp 中定义（不可变、可原子热替换）
    std::shared_ptr<void> dict_;
};

// 词库文件格式（二进制安全，按行）：
//   "0\t<词条原始字节>"   大小写敏感
//   "1\t<词条原始字节>"   忽略英文字母大小写
// 文件末尾允许一个换行；词条为空、标志非法或行为空均抛 DictError。
std::vector<Entry> load_entries_file(const std::string& path);

} // namespace sw
