#pragma once

#include <memory>
#include <string>
#include <cstddef>

// ============================================================================
// MemTable — 内存中的写缓冲区
//
// 【工作原理】
// 1. 所有写入先到这里（所以叫"写缓冲区"）
// 2. 底层用 SkipList 维护有序键值对
// 3. 满了（超过内存上限）就冻结，然后刷到磁盘上的 SSTable
// 4. 删除操作不真正删除，而是写入一个"墓碑"标记 — LSM-tree 的经典做法
//
// 【为什么删除不是真删除？】
// 假如同一个 key 在旧 SSTable 中也有值，真删了 MemTable 中的记录
// → 查询时会穿透到旧 SSTable，返回旧值（错误！）
// 所以删除 = 写一个墓碑，墓碑在查询时被解释为"此 key 已删除"
// ============================================================================

namespace lsm {

// 墓碑值 — 任何 key 对应的 value 等于它，就视为已删除
// 用了一个在实际业务中几乎不会出现的字符串
constexpr const char* TOMBSTONE = "\x01__TOMBSTONE__\x01";

class MemTable {
public:
    // memory_limit: 内存上限（字节），超过后 is_full() 返回 true
    explicit MemTable(size_t memory_limit = 4 * 1024 * 1024);  // 默认 4MB
    ~MemTable();

    // ---- 写操作 ----
    // 插入或更新。如果 key 已存在，覆盖旧值
    void put(const std::string& key, const std::string& value);

    // 逻辑删除：写入墓碑
    void remove(const std::string& key);

    // ---- 读操作 ----
    // 查询 key 对应的值。返回 true 表示找到（不是墓碑）
    // 返回 false 表示 key 不存在，或者已被删除
    bool get(const std::string& key, std::string& value) const;

    // 原始查询：返回 key 对应的原始值（不判断墓碑）
    // LSMTree::get() 需要用这个来区分"key 根本不存在"和"key 已被标记删除"
    // 因为如果是墓碑，就不应该去 SSTable 中寻找旧值了
    bool get_raw(const std::string& key, std::string& value) const;

    // ---- 遍历 ----
    // Iterator 供刷盘时使用 — 按 key 字典序遍历所有条目（包括墓碑）
    class Iterator {
    public:
        Iterator();                               // 空的"结束"迭代器
        ~Iterator();                              // 在 .cpp 中定义（PIMPL 析构需要）
        Iterator(Iterator&&) noexcept;            // 移动构造
        Iterator& operator=(Iterator&&) noexcept; // 移动赋值

        bool valid() const;
        void next();
        void seek(const std::string& key);  // 定位到第一个 ≥ key 的条目
        std::string key() const;
        std::string value() const;
    private:
        friend class MemTable;
        struct IterImpl;
        std::unique_ptr<IterImpl> impl_;
        explicit Iterator(std::unique_ptr<IterImpl> impl);  // 只由 MemTable 构造
    };

    Iterator begin() const;

    // ---- 状态 ----
    size_t size() const;           // 条目数
    size_t memory_used() const;    // 估算的内存占用（字节）
    bool is_full() const;          // 是否达到内存上限

private:
    // 前向声明 — 实现在 skiplist.h
    // 我们在 .cpp 中实例化 SkipList<std::string, std::string>
    struct Impl;
    std::unique_ptr<Impl> impl_;   // PIMPL 惯用法：隐藏模板实现细节
};

} // namespace lsm
