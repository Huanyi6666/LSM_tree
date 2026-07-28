#pragma once

#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

// ============================================================================
// SSTable — Sorted String Table（不可变的磁盘排序文件）
//
// 【SSTable 在整个 LSM-tree 中的角色】
// MemTable 写满了 → 冻结 → 按 key 顺序刷到磁盘 → 变成一个 SSTable
// SSTable 一旦写入就不再修改（不可变），这是 LSM-tree 写性能高的核心原因：
// - 不需要原地更新 → 不用随机磁盘 IO
// - 新数据写到新的 SSTable → 写都是顺序的
// - 旧数据被 Compaction 合并清理
//
// 【文件格式 v2 — 带 Bloom Filter】
// ┌──────────────────────┐
// │  Header (定长 32B)    │  magic, entry_count, index_interval
// │                       │  reserved[0..7] = index_region_offset
// │                       │  reserved[8..11]= bloom_offset (0=无)
// ├──────────────────────┤
// │  Data Region         │  entry 按 key 排序依次写入
// │  [key_len|key|       │
// │   val_len|value]*    │
// ├──────────────────────┤
// │  Bloom Filter        │  [num_hash(4B)][bitmap_bytes(4B)][bitmap]
// │  (可选)              │  概率数据结构，快速判断 key 是否存在
// ├──────────────────────┤
// │  Index Region        │  每隔 index_interval 条记录一个位置
// │  [key_len|key|       │  用于二分查找定位
// │   data_offset]*      │
// └──────────────────────┘
//
// 【查询流程（优化后）】
// 1. 打开文件，读 Header
// 2. ★ 检查 Bloom Filter → 如果说"不存在"，直接返回 false
// 3. 在 Index 区域二分查找 → 找到 ≤ 目标 key 的最大 index 条目
// 4. 从该 offset 开始顺序扫描 Data 区域，直到找到 key 或超过 key
// ============================================================================

namespace lsm {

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
    // 从 MemTable 的迭代器构建新 SSTable，key/value 均为字符串
    // bloom_bits_per_key: 每个 key 分配多少 bit 给 Bloom Filter（默认 10，~1% 误判率）
    //   传 0 表示不构建 Bloom Filter
    class MemTableIterator;  // 抽象接口，避免循环依赖
    static SSTable build(const std::string& filepath,
                         MemTableIterator& it,
                         int index_interval = 16,
                         int bloom_bits_per_key = 10);

    // ---- 查询 ----
    // 查找 key，成功返回 true 并写入 value
    // 注意：value 可能是 TOMBSTONE（调用方需要在上层处理）
    bool get(const std::string& key, std::string& value) const;

    // ---- Bloom Filter ----
    // 快速判断 key "可能"存在（不保证100%准确，但"不存在"是100%确定的）
    // 用于在二分查找前快速过滤掉"肯定不包含"的 SSTable
    bool maybe_contains(const std::string& key) const;

    // ---- 元信息 ----
    const std::string& filepath() const { return filepath_; }
    uint32_t entry_count() const { return entry_count_; }
    bool is_open() const { return file_.is_open(); }

    // ---- 迭代器 ----
    // 遍历所有条目，供 Compaction 使用
    class Iterator;
    Iterator begin() const;

private:
    // ---- 文件格式常量 ----
    static constexpr uint64_t MAGIC = 0x4C425453534D534CULL;  // "LSMSSTBL"
    static constexpr uint32_t VERSION = 1;
    static constexpr size_t HEADER_SIZE = 32;   // 头部定长 32 字节

    // 头部结构（序列化到文件开头）
    struct Header {
        uint64_t magic;          // 魔数，验证文件类型
        uint32_t version;        // 格式版本
        uint32_t entry_count;    // 条目总数
        uint32_t index_interval; // 索引间距（每 N 条一个索引点）
        uint8_t  reserved[12];   // 保留填充到 32 字节
    };

    // 索引条目（内存中）
    struct IndexEntry {
        std::string key;
        uint64_t data_offset;    // 该 key 在 Data Region 中的文件偏移
    };

    // 读写辅助方法（static — 不依赖实例，build() 可用）
    static void write_header(std::ofstream& out, const Header& hdr);
    static Header read_header(std::ifstream& in);
    static void write_entry(std::ofstream& out,
                            const std::string& key,
                            const std::string& value);
    static bool read_entry(std::ifstream& in,
                           std::string& key,
                           std::string& value);
    static std::vector<IndexEntry> read_index(std::ifstream& in,
                                              uint64_t index_start,
                                              uint32_t entry_count,
                                              uint32_t index_interval);

    // ---- 成员 ----
    std::string filepath_;
    mutable std::ifstream file_;     // mutable: const get() 中也可用
    uint32_t entry_count_;
    uint32_t index_interval_;
    std::vector<IndexEntry> index_;  // 内存中的索引

    // index 区域在文件中的起始位置（写完 data 后记录）
    uint64_t index_region_offset_;

    // ---- Bloom Filter 成员 ----
    bool         has_bloom_ = false;
    uint32_t     bloom_num_hash_ = 0;
    std::vector<uint8_t> bloom_bitmap_;
};

// ============================================================================
// MemTable 迭代器的抽象接口
// SSTable::build() 只需要 "能遍历键值对" 的东西，不关心它来自 MemTable 还是别处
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
// SSTable 迭代器 — 供 Compaction 按序遍历
// ============================================================================
class SSTable::Iterator {
public:
    Iterator();
    ~Iterator();
    Iterator(Iterator&&) noexcept;
    Iterator& operator=(Iterator&&) noexcept;

    bool valid() const;
    void next();
    std::string key() const;
    std::string value() const;
private:
    friend class SSTable;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit Iterator(std::unique_ptr<Impl> impl);
};

} // namespace lsm
