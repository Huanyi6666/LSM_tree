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
//这里指出一下实现逻辑：对一个值1234，无论是小端序还是大端序，其传入的val都是相同的
//但是其在内存中的储存逻辑不同，前者1234后者4321，对进行位运算后可以保证统一小端序保存到内存中
static void write_uint32(std::ofstream& out, uint32_t val) {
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
//上下两个的区别就是前者int32后者int64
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
    //通过计算字符串s的长度来放置s到out的内存中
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
// Bloom Filter 工具
// ============================================================================

// FNV-1a 64-bit hash（与 std::hash 搭配做双哈希）
// FNV: Fowler–Noll–Vo，简单且分布均匀的非加密哈希
//手动哈希
static uint64_t fnv1a_64(const std::string& s) {
    uint64_t hash = 14695981039346656037ULL;   // FNV offset basis
    for (char c : s) {
        hash ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
        hash *= 1099511628211ULL;               // FNV prime
    }
    return hash;
}

// 计算最优哈希函数数量：k = (bits_per_key) * ln(2)
static uint32_t optimal_num_hashes(int bits_per_key) {
    if (bits_per_key <= 0) return 0;
    // ln(2) ≈ 0.693, bits_per_key * 0.693 ≈ bits_per_key * 693 / 1000
    uint32_t k = static_cast<uint32_t>(bits_per_key * 0.693 + 0.5);
    return k < 1 ? 1 : k;
}

// 在位图中设置第 pos 位
static void bloom_set_bit(std::vector<uint8_t>& bitmap, uint64_t pos) {
    bitmap[pos / 8] |= (1U << (pos % 8));
}

// 在位图中读取第 pos 位
static bool bloom_get_bit(const std::vector<uint8_t>& bitmap, uint64_t pos) {
    return (bitmap[pos / 8] & (1U << (pos % 8))) != 0;
}

// 对 key 做 k 次哈希，调用 callback(pos) 对每个位置
template<typename Func>
static void bloom_hash(const std::string& key, uint32_t num_hashes, uint64_t bitmap_bits, Func callback) {
    uint64_t h1 = std::hash<std::string>{}(key);//std函数的哈希
    uint64_t h2 = fnv1a_64(key);
    // 双哈希: pos_i = (h1 + i * h2) % bitmap_bits(若h2%bits==0会导致只有一个bit标记位，大幅提升假阳性)
    for (uint32_t i = 0; i < num_hashes; ++i) {
        uint64_t pos = (h1 + i * h2) % bitmap_bits;//h1+ih2做双哈希
        //把双哈希得到的值进行bitmap映射
        callback(pos);
    }
}

// 将一个 key 插入 Bloom Filter
static void bloom_insert(const std::string& key, uint32_t num_hashes,
                          std::vector<uint8_t>& bitmap) {
    uint64_t bits = static_cast<uint64_t>(bitmap.size()) * 8;
    bloom_hash(key, num_hashes, bits, [&](uint64_t pos) {
        bloom_set_bit(bitmap, pos);
    });
}

// 检查 key 是否可能存在
static bool bloom_check(const std::string& key, uint32_t num_hashes,
                         const std::vector<uint8_t>& bitmap) {
    uint64_t bits = static_cast<uint64_t>(bitmap.size()) * 8;
    bool found = true;
    //逐位检查是否为1
    bloom_hash(key, num_hashes, bits, [&](uint64_t pos) {
        if (!bloom_get_bit(bitmap, pos)) found = false;
    });
    return found;
}

// ============================================================================
// Header 读写
// ============================================================================
void SSTable::write_header(std::ofstream& out, const SSTable::Header& hdr) {
    //根据传参hdr写入header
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
    //传入kv和指定处书写条目
    write_string(out, key);
    write_string(out, value);
}

bool SSTable::read_entry(std::ifstream& in,
                         std::string& key,
                         std::string& value) {
    if (in.eof() || in.peek() == EOF) {
        //若指针读到末尾
        return false;
    }
    //反之说明读到了
    key   = read_string(in);
    value = read_string(in);
    return !in.fail();//这里的返回不是单纯返回true是为了防止读取过程出现错误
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
    // 计算索引条目数量为条目数量
    uint32_t index_count = (entry_count + index_interval - 1) / index_interval;
    //把指针指向索引位置
    in.seekg(index_start);
    for (uint32_t i = 0; i < index_count; ++i) {
        //每经过一个索引就读一次索引对应的值与偏移量然后放入index
        IndexEntry ie;
        ie.key = read_string(in);
        ie.data_offset = read_uint64(in);
        index.push_back(std::move(ie));
    }
    //最后返回一个包含所有索引值与偏移量的vector index
    return index;
}

// ============================================================================
// 核心：构建 SSTable
// ============================================================================
SSTable SSTable::build(const std::string& filepath,
                       MemTableIterator& it,
                       int index_interval,
                       int bloom_bits_per_key) {
    // 【知识点】std::ofstream — 输出文件流
    // std::ios::binary 阻止文本模式转换（如 Windows 上 \n → \r\n）
    std::ofstream out(filepath, std::ios::binary);
    if (!out.is_open()) {
        throw std::runtime_error("Cannot create SSTable file: " + filepath);
    }

    // 第一阶段：写入 Data Region + 收集索引和所有 key
    //
    // 文件当前布局：
    // [ (预留 32 字节 header) ][ entry 0 ][ entry 1 ]...
    //
    // 同时收集所有 key（用于后续构建 Bloom Filter）和索引条目
    out.seekp(HEADER_SIZE);  // 跳过 header

    std::vector<IndexEntry> index;
    std::vector<std::string> all_keys;   // 收集所有 key 供 Bloom Filter 使用
    uint32_t count = 0;

    while (it.valid()) {
        // 每隔 index_interval 条，记录当前位置为索引点
        if (count % index_interval == 0) {
            IndexEntry ie;
            ie.key = it.key();
            ie.data_offset = out.tellp();  // 【知识点】tellp() = 当前写入位置
            index.push_back(std::move(ie));
        }
        all_keys.push_back(it.key());  // 收集 key
        write_entry(out, it.key(), it.value());
        it.next();
        ++count;
    }

    // ---- Bloom Filter 构建 ----
    uint64_t bloom_offset = 0;
    uint32_t num_hashes = 0;
    uint32_t bitmap_bytes = 0;

    if (bloom_bits_per_key > 0 && count > 0) {
        // 计算哈希函数个数
        num_hashes = optimal_num_hashes(bloom_bits_per_key);
        uint64_t total_bits = static_cast<uint64_t>(count) * bloom_bits_per_key;
        // bitmap 至少 8 字节（64 bit），且是字节对齐的
        bitmap_bytes = static_cast<uint32_t>((total_bits + 7) / 8);
        if (bitmap_bytes < 8) bitmap_bytes = 8;

        // 构建位图
        std::vector<uint8_t> bitmap(bitmap_bytes, 0);
        for (const auto& k : all_keys) {
            bloom_insert(k, num_hashes, bitmap);
        }

        // 记录 Bloom Filter 区域起始位置，写入文件
        bloom_offset = out.tellp();
        write_uint32(out, num_hashes);
        write_uint32(out, bitmap_bytes);
        out.write(reinterpret_cast<const char*>(bitmap.data()), bitmap_bytes);
    }

    // 第二阶段：写入 Index Region
    // 索引紧跟在 Bloom Filter 后面（如果没有 Bloom Filter，则紧跟在 Data 后面）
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
    // 把index起始位置放入hdr.reserved记录
    std::memcpy(hdr.reserved, &index_start, sizeof(index_start));
    // hdr.reserved下一位就是bloom过滤器的起始位置
    std::memcpy(hdr.reserved + 8, &bloom_offset, sizeof(uint32_t));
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
    , has_bloom_(false)
    , bloom_num_hash_(0)
{
    // 【知识点】打开已有文件并解析 header + bloom + index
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

    // 从 reserved 读取 index_region_offset
    uint64_t idx_off = 0;
    std::memcpy(&idx_off, hdr.reserved, 8);
    if (idx_off > 0) {
        index_region_offset_ = idx_off;
    } else {
        throw std::runtime_error("SSTable missing index offset (old format?)");
    }

    // ---- 读取 Bloom Filter ----
    // reserved[8..11]: bloom_offset（0 = 旧格式，没有 Bloom Filter）
    uint32_t bloom_off = 0;
    //获取bloom偏移量(bloom filter起始地址)
    std::memcpy(&bloom_off, hdr.reserved + 8, sizeof(uint32_t));
    //若存在bloomfilter则进行后续操作
    if (bloom_off > 0 && bloom_off < index_region_offset_) {
        // 跳到 Bloom Filter 区域
        file_.seekg(bloom_off);
        bloom_num_hash_ = read_uint32(file_);
        uint32_t bitmap_bytes = read_uint32(file_);

        if (bloom_num_hash_ > 0 && bitmap_bytes > 0 &&
            bloom_off + 8 + bitmap_bytes <= index_region_offset_) {
            bloom_bitmap_.resize(bitmap_bytes);
            file_.read(reinterpret_cast<char*>(bloom_bitmap_.data()), bitmap_bytes);
            has_bloom_ = !file_.fail();
        }
    }
    // 如果 bloom_off == 0，has_bloom_ 保持 false（旧文件兼容）

    // 读取索引到内存
    index_ = read_index(file_, index_region_offset_,
                        entry_count_, index_interval_);
}
//析构定义
SSTable::~SSTable() {
    if (file_.is_open()) {
        file_.close();
    }
}
//使得sstable可以被移动
SSTable::SSTable(SSTable&& other) noexcept
    : filepath_(std::move(other.filepath_))
    , file_(std::move(other.file_))
    , entry_count_(other.entry_count_)
    , index_interval_(other.index_interval_)
    , index_(std::move(other.index_))
    , index_region_offset_(other.index_region_offset_)
    , has_bloom_(other.has_bloom_)
    , bloom_num_hash_(other.bloom_num_hash_)
    , bloom_bitmap_(std::move(other.bloom_bitmap_))
{
    other.entry_count_ = 0;
    other.has_bloom_ = false;
}

SSTable& SSTable::operator=(SSTable&& other) noexcept {
    if (this != &other) {
        if (file_.is_open()) file_.close();
        filepath_           = std::move(other.filepath_);
        file_               = std::move(other.file_);
        entry_count_        = other.entry_count_;
        index_interval_     = other.index_interval_;
        index_              = std::move(other.index_);
        index_region_offset_ = other.index_region_offset_;
        has_bloom_          = other.has_bloom_;
        bloom_num_hash_     = other.bloom_num_hash_;
        bloom_bitmap_       = std::move(other.bloom_bitmap_);
        other.entry_count_  = 0;
        other.has_bloom_    = false;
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

    // ★ Bloom Filter 快速过滤：如果明确不存在，直接返回
    if (!maybe_contains(key)) {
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
// Bloom Filter 查询
// ============================================================================
bool SSTable::maybe_contains(const std::string& key) const {
    // 如果没有 Bloom Filter（旧文件），保守返回 true（"可能存在"）
    if (!has_bloom_) {
        return true;
    }
    return bloom_check(key, bloom_num_hash_, bloom_bitmap_);
}

// ============================================================================
// 迭代器 — 从头顺序读取所有条目
// ============================================================================
struct SSTable::Iterator::Impl {
    std::ifstream file;
    uint32_t remaining;
    std::string current_key;
    std::string current_value;
    bool valid_flag;

    Impl(const std::string& path, uint32_t count)
        : remaining(count), valid_flag(false) {
        file.open(path, std::ios::binary);
        if (file.is_open()) {
            // 跳过 header，定位到 Data Region 起点
            file.seekg(SSTable::HEADER_SIZE);
            // 预读第一条条目
            advance();
        }
    }

    // 读取下一条 key-value 到 current_key / current_value
    void advance() {
        if (remaining == 0 || !file.is_open() || file.eof() || file.peek() == EOF) {
            valid_flag = false;
            return;
        }
        current_key   = read_string(file);
        current_value = read_string(file);
        if (file.fail()) {
            valid_flag = false;
            return;
        }
        valid_flag = true;
        --remaining;
    }
};

SSTable::Iterator::Iterator() : impl_(nullptr) {}
SSTable::Iterator::Iterator(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

// PIMPL 析构和移动必须在 .cpp 中定义（Impl 在此才是完整类型）
SSTable::Iterator::~Iterator() = default;
SSTable::Iterator::Iterator(Iterator&&) noexcept = default;
SSTable::Iterator& SSTable::Iterator::operator=(Iterator&&) noexcept = default;

bool SSTable::Iterator::valid() const {
    return impl_ && impl_->valid_flag;
}

void SSTable::Iterator::next() {
    if (impl_) impl_->advance();
}

std::string SSTable::Iterator::key() const {
    return impl_ ? impl_->current_key : std::string{};
}

std::string SSTable::Iterator::value() const {
    return impl_ ? impl_->current_value : std::string{};
}

SSTable::Iterator SSTable::begin() const {
    auto impl = std::make_unique<Iterator::Impl>(filepath_, entry_count_);
    return Iterator(std::move(impl));
}

} // namespace lsm
