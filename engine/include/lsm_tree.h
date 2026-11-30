#pragma once

#include "block_cache.h"

#include <memory>
#include <string>
#include <vector>

// ============================================================================
// LSMTree — LSM-Tree 存储引擎的总控制器
//
// 【整体架构（回顾）】
//   put/remove → MemTable（内存写缓冲）
//                   ↓ 写满了
//              冻结 → 刷盘 → SSTable（不可变）
//                   ↓
//              新 MemTable 接替写入
//
//   get → MemTable 查找 → 找不到 → 遍历 SSTable 列表（新→旧）→ 找到返回
//
// 【当前版本 (v1) 实现了什么】
// - put / get / remove 基本操作
// - MemTable 满了自动刷盘
// - 多 SSTable 的层级查找
//
// 【v1 实现了什么】
// - put / get / remove 基本操作 + WAL 崩溃恢复
// - Compaction：合并所有 SSTable，去重，清理墓碑
//
// 【后续版本计划】
// - Bloom Filter（加速 SSTable 查询）
// - 范围查询（range scan）
// - 分层 Compaction（Leveled Compaction）
// ============================================================================

namespace lsm {

class MemTable;
class SSTable;
class WAL;

class LSMTree {
public:
    // data_dir: 存放 SSTable 文件的目录
    // memtable_limit: 单个 MemTable 的内存上限（字节）
    // block_cache_limit: 读侧块缓存容量（字节），0 表示禁用缓存

    //初始化，如果没有指定则默认目录为lsm_data，memtable大小为4*1024*1024
    explicit LSMTree(const std::string& data_dir = "lsm_data",
                     size_t memtable_limit = 4 * 1024 * 1024,
                     size_t block_cache_limit = 64 * 1024 * 1024);
    ~LSMTree();

    // 禁止拷贝(固定语法记住即可，把=赋值和=复制功能全部删除)
    LSMTree(const LSMTree&) = delete;
    LSMTree& operator=(const LSMTree&) = delete;

    // ---- 核心操作 ----
    //做接口给后续实现
    void put(const std::string& key, const std::string& value);
    bool get(const std::string& key, std::string& value);
    void remove(const std::string& key);

    // ---- 管理 ----
    // 强制将当前 MemTable 刷到磁盘（比如关闭数据库前）
    void flush();

    // 合并所有 SSTable 为一个，消除重复 key，清理墓碑
    // 返回合并后的 SSTable 数量（0 或 1）
    size_t compact();

    // ---- 范围查询 ----
    // 返回一个迭代器，定位到第一个 ≥ start_key 的条目
    // start_key 为空字符串则从第一条开始遍历
    // 迭代器内部合并 MemTable + 所有 SSTable，自动去重并跳过墓碑
    class Iterator;
    Iterator scan(const std::string& start_key = "") const;

    // 获取当前 SSTable 数量（用于调试/测试）
    size_t sstable_count() const { return sstables_.size(); }

    // 获取读侧缓存统计（调试/压测用）
    BlockCache::Stats block_cache_stats() const;

private:
    // 内部：将当前 MemTable 冻结并刷盘
    void flush_memtable();

    // 生成唯一的 SSTable 文件名
    std::string next_sstable_path() const;

    std::string data_dir_;
    size_t memtable_limit_;
    std::unique_ptr<MemTable> memtable_;          // 当前活跃的 MemTable
    std::unique_ptr<WAL> wal_;                    // 预写日志（崩溃恢复）

    // 读侧块缓存；所有 SSTable 共享同一个实例
    std::unique_ptr<BlockCache> block_cache_;

    // SSTable 列表：按从新到旧排列（最新的在第 0 位）
    std::vector<std::unique_ptr<SSTable>> sstables_;

    int sstable_seq_;   // 自增序号，用来生成不重名文件
};

// ============================================================================
// LSMTree::Iterator — 范围查询迭代器
//
// 内部合并 MemTable 与所有 SSTable，按 key 有序遍历，
// 同 key 取最新版本，自动跳过墓碑。
// ============================================================================
class LSMTree::Iterator {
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
    friend class LSMTree;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit Iterator(std::unique_ptr<Impl> impl);
};

} // namespace lsm
