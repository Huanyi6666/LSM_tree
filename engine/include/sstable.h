#pragma once

#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

// ============================================================================
// SSTable — Sorted String Table（不可变的磁盘排序文件）
//
// 【文件格式 v3 — Block-based + Bloom Filter + CRC 校验】
//
// ┌──────────────────────────────┐
// │  Header (定长 40B)            │
// │  magic(8) | version(4)=3     │
// │  entry_count(4)               │  全部条目总数
// │  block_size(4)                │  每块目标字节数（默认 4096）
// │  block_index_offset(8)       │  块索引区起始位置
// │  bloom_offset(8)             │  Bloom Filter 起始位置 (0=无)
// │  padding(4)                  │  预留
// ├──────────────────────────────┤
// │  Block 0                     │
// │  [min_key_len(4)][min_key]   │  块内最小 key
// │  [max_key_len(4)][max_key]   │  块内最大 key
// │  [num_entries(4)]            │  块内条目数
// │  [data_bytes(4)]             │  块内 entry 数据总字节数
// │  [entry 0][entry 1]...       │  key_len|key|val_len|value...
// │  [crc32(4)]                  │  整个块的校验和
// ├──────────────────────────────┤
// │  Block 1...                  │
// ├──────────────────────────────┤
// │  Bloom Filter（可选）         │
// │  [num_hash(4)][bm_bytes(4)]  │
// │  [bitmap...]                 │
// ├──────────────────────────────┤
// │  Block Index                 │
// │  [num_blocks(4)]             │
// │  [min_key][block_offset(8B)]*│  按 min_key 排序，用于二分查找
// └──────────────────────────────┘
//
// 【查询流程】
// 1. Bloom Filter → 是否存在？否 → 直接返回 false
// 2. 块索引二分查找 → 定位到可能包含 key 的块
// 3. 读块头 → 检查 key 是否在 [min_key, max_key] 范围内
// 4. 校验 CRC-32 → 数据损坏立刻抛异常（不返回错误数据）
// 5. 块内顺序扫描 → 找到 key 或超过 max_key
//
// 【v3 相比 v2 的改进】
// - 每个块尾部追加 CRC-32 校验和，读取时验证，检测磁盘静默损坏
// - CRC 覆盖块头 + 所有条目，任何字节翻转都会被捕获
// ============================================================================

namespace lsm {

class BlockCache;

class SSTable {
public:
    // ---- 构造 ----
    SSTable();                          // 空的 SSTable（不关联文件）
    explicit SSTable(const std::string& filepath);  // 打开已有 SSTable
    ~SSTable();

    // 禁止拷贝（文件句柄不应被复制）
    SSTable(const SSTable&) = delete;
    SSTable& operator=(const SSTable&) = delete;

    // 支持移动
    SSTable(SSTable&&) noexcept;
    SSTable& operator=(SSTable&&) noexcept;

    // ---- 构建（静态工厂方法）----
    // block_size: 每个数据块的目标大小（字节），默认 4096
    // bloom_bits_per_key: Bloom Filter 参数，0 = 禁用
    class MemTableIterator;  // 抽象接口，避免循环依赖
    static SSTable build(const std::string& filepath,
                         MemTableIterator& it,
                         uint32_t block_size = 4096,
                         int bloom_bits_per_key = 10);

    // ---- 查询 ----
    bool get(const std::string& key, std::string& value) const;

    // 绑定一个读侧缓存；nullptr 表示不走缓存。
    // 由 LSMTree 统一持有 cache，SSTable 只保存非拥有指针。
    void set_cache(BlockCache* cache) { cache_ = cache; }

    // ---- Bloom Filter ----
    bool maybe_contains(const std::string& key) const;

    // ---- 元信息 ----
    const std::string& filepath() const { return filepath_; }
    uint32_t entry_count() const { return entry_count_; }
    bool is_open() const { return file_.is_open(); }

    // ---- 迭代器 ----
    class Iterator;
    Iterator begin() const;

private:
    // ---- 文件格式常量 ----
    static constexpr uint64_t MAGIC = 0x4C425453534D534CULL;  // "LSMSSTBL"
    static constexpr uint32_t VERSION = 3;   // v3: block-based + CRC checksum
    static constexpr size_t HEADER_SIZE = 40;

    // 头部结构
    struct Header {
        uint64_t magic;
        uint32_t version;
        uint32_t entry_count;
        uint32_t block_size;       // v1 叫 index_interval，v2 复用为 block_size
        // 两个偏移量用真字段声明，而不是塞进字节数组：
        // 这样写入走 write_uint64 显式小端序列化，与其余字段一致，
        // 避免之前 memcpy 主机字节序带来的跨平台不一致问题
        uint64_t block_index_offset;  // 块索引区起始位置
        uint64_t bloom_offset;        // Bloom Filter 起始位置 (0=无)
        uint32_t padding;             // 预留 4 字节，保持 header 总长 40B
    };

    // 块元数据（内存中的块索引条目）
    struct BlockMeta {
        std::string min_key;
        std::string max_key;
        uint64_t offset;          // 块在文件中的起始位置
        uint32_t num_entries;     // 块内条目数
        uint32_t data_bytes;      // 块内 entry 数据总字节数
    };

    // 读写辅助方法
    static void write_header(std::ofstream& out, const Header& hdr);
    static Header read_header(std::ifstream& in);
    static void write_entry(std::ofstream& out,
                            const std::string& key,
                            const std::string& value);
    static bool read_entry(std::ifstream& in,
                           std::string& key,
                           std::string& value);

    // 读一个完整的块（给定 offset，解析元数据和所有条目）
    static BlockMeta read_block_meta(std::ifstream& in, uint64_t offset);

    // ---- 成员 ----
    std::string filepath_;
    mutable std::ifstream file_;
    uint32_t entry_count_ = 0;
    uint32_t block_size_ = 0;
    std::vector<BlockMeta> block_index_;   // 块索引（按 min_key 排序）

    // ---- Bloom Filter 成员 ----
    bool         has_bloom_ = false;
    uint32_t     bloom_num_hash_ = 0;
    std::vector<uint8_t> bloom_bitmap_;

    // 默认不使用blockcache，使用setcache函数设置cache
    BlockCache* cache_ = nullptr;
};

// ============================================================================
// MemTable 迭代器的抽象接口
// ============================================================================
class SSTable::MemTableIterator {
public:
    virtual ~MemTableIterator() = default;
    virtual bool valid() const = 0;
    virtual void next() = 0;
    virtual std::string key() const = 0;
    virtual std::string value() const = 0;
};

// ============================================================================
// SSTable 迭代器 — 供 Compaction 按序遍历所有块
// ============================================================================
class SSTable::Iterator {
public:
    Iterator();
    ~Iterator();
    Iterator(Iterator&&) noexcept;
    Iterator& operator=(Iterator&&) noexcept;

    bool valid() const;
    void next();
    void seek(const std::string& key);  // 定位到第一个 ≥ key 的条目
    std::string key() const;
    std::string value() const;
private:
    friend class SSTable;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit Iterator(std::unique_ptr<Impl> impl);
};

// ============================================================================
// CRC-32 校验工具（IEEE 802.3 标准，zlib 同款）
//
// 供 SSTable 块级完整性校验使用，也方便测试直接验证正确性。
// 标准测试向量：crc32_checksum("123456789", 9) == 0xCBF43926
// ============================================================================
uint32_t crc32_checksum(const void* data, size_t len);

} // namespace lsm
