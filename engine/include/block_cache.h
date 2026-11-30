#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// ============================================================================
// BlockCache — SSTable 的读侧块缓存
//
// 【为什么只做读侧？】
// SSTable 是不可变文件，写入由 WAL + MemTable 负责；缓存里的块永远不会
// 变成脏页，所以不需要回写、flush 或日志保护。
//
// 【缓存什么？】
// 只缓存已经通过 CRC 校验、解析出 min/max key 和 entries 数据区的 block。
// 命中时可以省掉一次 seek/read/CRC/块头解析；未命中才走原来的磁盘路径。
//
// 【为什么用 Clock？】
// 单线程下 Clock 比完整 LRU 更容易实现，也不需要额外的链表节点；
// 每个条目有一个 referenced 位，顺序扫描时不会每命中一次就搬动链表。
//
// 【边界】
// - 第一版只服务 SSTable::get；scan/compaction 走 Iterator，故意绕过缓存。
// - find() 返回的指针只在本次单线程调用内有效，调用 insert() 后不要继续持有。
// - capacity_bytes == 0 表示禁用缓存。
// ============================================================================

namespace lsm {

class BlockCache {
public:
    struct Block {//块包含key最大最小值，条目数和条目
        std::string min_key;
        std::string max_key;
        uint32_t num_entries = 0;
        uint32_t data_bytes = 0;
        std::string entries;     // 块内 entries 数据区，已经通过 CRC 校验
        size_t charge = 0;       // 估算占用字节数，由 cache 计算
    };

    struct Stats {
        //记录命中未命中等等状态数据
        uint64_t hits = 0;
        uint64_t misses = 0;
        uint64_t evictions = 0;
        uint64_t inserts = 0;
        uint64_t bypasses = 0;
        uint64_t invalidations = 0;
        size_t resident_bytes = 0;
        size_t capacity_bytes = 0;
    };
    //缓存默认大小64MB
    explicit BlockCache(size_t capacity_bytes = 64 * 1024 * 1024);
    ~BlockCache();
    
    //取消复制构造
    BlockCache(const BlockCache&) = delete;
    BlockCache& operator=(const BlockCache&) = delete;

    // 查找块；命中会设置 Clock 的 referenced 位。
    // 返回 nullptr 表示未命中、缓存禁用或条目已被淘汰。
    const Block* find(const std::string& filepath, uint64_t offset);

    // 插入已验证的块；容量不足时按 Clock 淘汰。
    // 返回 false 表示缓存禁用，或这个块本身大于整个 cache。
    bool insert(const std::string& filepath, uint64_t offset, Block block);

    // compaction 删除旧 SSTable 前调用，避免缓存继续引用旧文件。
    void invalidate_file(const std::string& filepath);

    // 一次扫描失效多个旧 SSTable，避免 compact 对每个路径重复扫描全 cache。
    void invalidate_files(const std::vector<std::string>& filepaths);

    // 清空条目并重置统计；主要供测试使用。
    void clear();

    Stats stats() const;
    size_t capacity_bytes() const { return capacity_bytes_; }

private:
    struct Key {//Key包含当前sstable的路径和block在当前sstable的偏移量
        std::string filepath;
        uint64_t offset = 0;
        //只有在filepath和offset相同时返回true，用于判断key是否真实存在于当前Blcok
        bool operator==(const Key& other) const {
            return offset == other.offset && filepath == other.filepath;
        }
    };

    struct KeyHash {//对key计算哈希
        size_t operator()(const Key& key) const {
            size_t h = std::hash<std::string>{}(key.filepath);
            h ^= std::hash<uint64_t>{}(key.offset)
                + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            //先对path和offset分别进行一次哈希，然后手动做一次哈希作为哈希结果
            return h;
        }
    };
    //每个entry存储了一块block和一个KEY，这个key是通过sstable+offset独一标识的
    struct Entry {
        Key key;//唯一标识
        Block block;//具体存储的数据
        bool referenced = false;
        //clock算法的核心，当referenced为true，当前entry不会被释放
        //当所有entry都为true是全部重置为flase再进行删除
    };

    void evict_one();
    static size_t charge_of(const Block& block);

    size_t capacity_bytes_;
    size_t resident_bytes_ = 0;
    size_t hand_ = 0;
    //entrys_是包括了所有block的哈希表
    std::unordered_map<Key, std::unique_ptr<Entry>, KeyHash> entries_;
    std::vector<Entry*> clock_;
    Stats stats_;
};

} // namespace lsm
