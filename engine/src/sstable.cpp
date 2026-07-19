// SSTable 实现 — 这里你会学到 C++ 文件 I/O 的核心操作
#include "sstable.h"

#include <algorithm>
#include <cstring>   // memcpy
#include <iostream>
#include <memory>

namespace lsm {

// ============================================================================
// 工具函数：读写整数（小端序，跨平台安全）
// ============================================================================

// 【知识点】为什么不用 fstream 直接 >> 或 write(&int, 4)？
// 因为不同 CPU 的字节序可能不同（x86 是小端，网络是大端）。
// 这里统一用小端序（least significant byte first）写入，读取时也按小端解码。
// 另外 write(&int, 4) 在 int 不是 4 字节的平台上也会有麻烦。

static void write_uint32(std::ofstream& out, uint32_t val) {
    // 小端：低位字节在前
    uint8_t buf[4];
    buf[0] = val & 0xFF;
    buf[1] = (val >> 8) & 0xFF;
    buf[2] = (val >> 16) & 0xFF;
    buf[3] = (val >> 24) & 0xFF;
    out.write(reinterpret_cast<const char*>(buf), 4);
}

static uint32_t read_uint32(std::ifstream& in) {
    uint8_t buf[4];
    in.read(reinterpret_cast<char*>(buf), 4);
    return buf[0] | (buf[1] << 8) | (buf[2] << 16) | (buf[3] << 24);
}

static void write_uint64(std::ofstream& out, uint64_t val) {
    uint8_t buf[8];
    for (int i = 0; i < 8; ++i) {
        buf[i] = (val >> (i * 8)) & 0xFF;
    }
    out.write(reinterpret_cast<const char*>(buf), 8);
}

static uint64_t read_uint64(std::ifstream& in) {
    uint8_t buf[8];
    in.read(reinterpret_cast<char*>(buf), 8);
    uint64_t val = 0;
    for (int i = 0; i < 8; ++i) {
        val |= static_cast<uint64_t>(buf[i]) << (i * 8);
    }
    return val;
}

// 【知识点】写入变长字符串 = 先写长度（4 字节），再写数据
// 这是最常见最简单的二进制序列化格式（也叫 length-prefixed string）
static void write_string(std::ofstream& out, const std::string& s) {
    write_uint32(out, static_cast<uint32_t>(s.size()));
    out.write(s.data(), s.size());
}

static std::string read_string(std::ifstream& in) {
    uint32_t len = read_uint32(in);
    std::string s(len, '\0');
    in.read(&s[0], len);
    return s;
}

// ============================================================================
// Header 读写
// ============================================================================
void SSTable::write_header(std::ofstream& out, const SSTable::Header& hdr) {
    write_uint64(out, hdr.magic);
    write_uint32(out, hdr.version);
    write_uint32(out, hdr.entry_count);
    write_uint32(out, hdr.index_interval);
    // 写入 reserved 字段（包含 index_region_offset）
    out.write(reinterpret_cast<const char*>(hdr.reserved), sizeof(hdr.reserved));
}

SSTable::Header SSTable::read_header(std::ifstream& in) {
    Header hdr;
    hdr.magic          = read_uint64(in);
    hdr.version        = read_uint32(in);
    hdr.entry_count    = read_uint32(in);
    hdr.index_interval = read_uint32(in);
    in.read(reinterpret_cast<char*>(hdr.reserved), sizeof(hdr.reserved));
    return hdr;
}

// ============================================================================
// 条目读写
// ============================================================================
void SSTable::write_entry(std::ofstream& out,
                          const std::string& key,
                          const std::string& value) {
    write_string(out, key);
    write_string(out, value);
}

bool SSTable::read_entry(std::ifstream& in,
                         std::string& key,
                         std::string& value) {
    if (in.eof() || in.peek() == EOF) {
        return false;
    }
    key   = read_string(in);
    value = read_string(in);
    return !in.fail();
}

// ============================================================================
// 索引读写
// ============================================================================
std::vector<SSTable::IndexEntry>
SSTable::read_index(std::ifstream& in,
                    uint64_t index_start,
                    uint32_t entry_count,
                    uint32_t index_interval) {
    std::vector<IndexEntry> index;
    // 计算索引条目数量
    uint32_t index_count = (entry_count + index_interval - 1) / index_interval;

    in.seekg(index_start);
    for (uint32_t i = 0; i < index_count; ++i) {
        IndexEntry ie;
        ie.key = read_string(in);
        ie.data_offset = read_uint64(in);
        index.push_back(std::move(ie));
    }
    return index;
}

// ============================================================================
// 核心：构建 SSTable
// ============================================================================
SSTable SSTable::build(const std::string& filepath,
                       MemTableIterator& it,
                       int index_interval) {
    // 【知识点】std::ofstream — 输出文件流
    // std::ios::binary 阻止文本模式转换（如 Windows 上 \n → \r\n）
    std::ofstream out(filepath, std::ios::binary);
    if (!out.is_open()) {
        throw std::runtime_error("Cannot create SSTable file: " + filepath);
    }

    // 第一阶段：写入 Data Region（先跳过 header，写完 data 再回填）
    //
    // 文件当前布局：
    // [ (预留 32 字节 header) ][ entry 0 ][ entry 1 ]...
    //
    // 为什么要跳过 header 先不写？
    // → 因为 header 里需要 entry_count，但我们现在还不知道总共有多少条目。
    //    所以我们先跳过 32 字节，写完所有条目后再回来填 header。

    out.seekp(HEADER_SIZE);  // 跳过 header

    // 在内存中积累索引（稀疏索引：每 index_interval 条记录一个位置）
    std::vector<IndexEntry> index;
    uint32_t count = 0;

    while (it.valid()) {
        // 每隔 index_interval 条，记录当前位置为索引点
        if (count % index_interval == 0) {
            IndexEntry ie;
            ie.key = it.key();
            ie.data_offset = out.tellp();  // 【知识点】tellp() = 当前写入位置
            index.push_back(std::move(ie));
        }

        write_entry(out, it.key(), it.value());
        it.next();
        ++count;
    }

    // 第二阶段：写入 Index Region
    // 索引紧跟在数据后面
    uint64_t index_start = out.tellp();  // 记下索引起始位置
    for (const auto& ie : index) {
        write_string(out, ie.key);
        write_uint64(out, ie.data_offset);
    }

    // 第三阶段：回填 Header
    out.seekp(0);  // 回到文件开头
    Header hdr;
    hdr.magic          = MAGIC;
    hdr.version        = VERSION;
    hdr.entry_count    = count;
    hdr.index_interval = static_cast<uint32_t>(index_interval);
    std::memset(hdr.reserved, 0, sizeof(hdr.reserved));
    // 在 reserved[0..7] 中存储 index_region_offset，方便后续读取
    std::memcpy(hdr.reserved, &index_start, sizeof(index_start));
    write_header(out, hdr);

    out.close();

    // 返回可读的 SSTable
    SSTable table(filepath);
    return table;
}

// ============================================================================
// 构造 / 析构 / 移动
// ============================================================================
SSTable::SSTable()
    : filepath_()
    , entry_count_(0)
    , index_interval_(0)
    , index_region_offset_(0)
{}

SSTable::SSTable(const std::string& filepath)
    : filepath_(filepath)
    , entry_count_(0)
    , index_interval_(0)
    , index_region_offset_(0)
{
    // 【知识点】打开已有文件并解析 header + index
    file_.open(filepath, std::ios::binary);
    if (!file_.is_open()) {
        throw std::runtime_error("Cannot open SSTable: " + filepath);
    }

    Header hdr = read_header(file_);

    // 验证魔数
    if (hdr.magic != MAGIC) {
        throw std::runtime_error("Invalid SSTable file (bad magic): " + filepath);
    }

    entry_count_     = hdr.entry_count;
    index_interval_  = hdr.index_interval;

    // 计算 index 区域位置
    // index 紧跟在 data 后面。我们需要计算 data 的大小。
    // 但更简单的方法：在 build() 时我们没记录 index_start，
    // 这里我们改一下策略：把 index_start 写到 header 的保留字段里。

    // 算了，用更简单的方法：把 index_region_offset 写到 header 中
    // 我稍微改一下 header 设计...
    // 实际上，我们可以在构造函数中通过扫描来找到 index 区域。
    // 但为了简单，让我重新设计：用 reserved 的前 8 字节存储 index_offset。

    // 好，当前 reserved[0..7] 存了 index_offset（如果文件是新版格式的话）
    // 我们先尝试从 reserved 中读出：
    uint64_t idx_off = 0;
    std::memcpy(&idx_off, hdr.reserved, 8);
    if (idx_off > 0) {
        index_region_offset_ = idx_off;
    } else {
        // 老格式：需要手动扫描找到 index 区域
        // 这里暂时先报错，因为我们的 build() 会写这个字段
        throw std::runtime_error("SSTable missing index offset (old format?)");
    }

    // 读取索引到内存
    index_ = read_index(file_, index_region_offset_,
                        entry_count_, index_interval_);
}

SSTable::~SSTable() {
    if (file_.is_open()) {
        file_.close();
    }
}

SSTable::SSTable(SSTable&& other) noexcept
    : filepath_(std::move(other.filepath_))
    , file_(std::move(other.file_))
    , entry_count_(other.entry_count_)
    , index_interval_(other.index_interval_)
    , index_(std::move(other.index_))
    , index_region_offset_(other.index_region_offset_)
{
    other.entry_count_ = 0;
}

SSTable& SSTable::operator=(SSTable&& other) noexcept {
    if (this != &other) {
        if (file_.is_open()) file_.close();
        filepath_      = std::move(other.filepath_);
        file_          = std::move(other.file_);
        entry_count_   = other.entry_count_;
        index_interval_ = other.index_interval_;
        index_          = std::move(other.index_);
        index_region_offset_ = other.index_region_offset_;
        other.entry_count_ = 0;
    }
    return *this;
}

// ============================================================================
// 查询
// ============================================================================
bool SSTable::get(const std::string& key, std::string& value) const {
    if (!file_.is_open() || index_.empty()) {
        return false;
    }

    // 第一步：在索引中二分查找
    // 找 ≤ key 的最大索引条目
    // 【知识点】std::lower_bound 返回第一个 ≥ key 的位置
    auto cmp = [](const IndexEntry& ie, const std::string& k) {
        return ie.key < k;
    };

    auto it = std::lower_bound(index_.begin(), index_.end(), key, cmp);

    // 如果第一个就比 key 大，或者到了末尾
    if (it != index_.begin()) {
        --it;  // 退到 ≤ key 的位置
    }
    if (it->key > key) {
        return false;  // 所有 key 都比目标大
    }

    // 第二步：从索引指向的 data offset 开始顺序扫描
    file_.clear();  // 清除可能的 EOF 标志
    file_.seekg(it->data_offset);

    std::string cur_key, cur_val;
    int remaining = static_cast<int>(index_interval_) + 1;  // 最多扫描这么多条
    while (remaining-- > 0 && read_entry(file_, cur_key, cur_val)) {
        if (cur_key == key) {
            value = cur_val;
            return true;
        }
        if (cur_key > key) {
            break;  // 已超过，不用继续
        }
    }
    return false;
}

// ============================================================================
// 迭代器 — 从头顺序读取所有条目
// ============================================================================
struct SSTable::Iterator::Impl {
    std::ifstream file;
    uint32_t remaining;

    Impl(const std::string& path, uint32_t count)
        : remaining(count) {
        file.open(path, std::ios::binary);
        // 跳过 header
        file.seekg(SSTable::HEADER_SIZE);
    }
};

SSTable::Iterator::Iterator() : impl_(nullptr) {}
SSTable::Iterator::Iterator(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

bool SSTable::Iterator::valid() const {
    return impl_ && impl_->remaining > 0 && impl_->file.is_open() && !impl_->file.eof();
}

void SSTable::Iterator::next() {
    if (!impl_) return;
    // 跳过当前条目
    // 注意：这里我们需要先读到 key 和 value 再前进
    // 但实际上 next() 应该在调用者已经消费了 key/value 之后再调用
    // 所以这里只需要 --remaining（消费由 valid() + key() + value() 完成）
    if (impl_->remaining > 0) {
        --impl_->remaining;
    }
}

std::string SSTable::Iterator::key() const {
    // 暂不实现完整逻辑 — 迭代器在 v1 中主要用于 Compaction
    // Compaction 真正需要时会重新审视这里的实现
    return {};
}

std::string SSTable::Iterator::value() const {
    return {};
}

SSTable::Iterator SSTable::begin() const {
    auto impl = std::make_unique<Iterator::Impl>(filepath_, entry_count_);
    return Iterator(std::move(impl));
}

} // namespace lsm
