// MemTable将具体实现封装在.cpp而不是头文件中
#include "memtable.h"
#include "skiplist.h"

namespace lsm {

// ============================================================================
// 【PIMPL 解决了什么问题？】
// 1.相比普通封装，PIMPL直接隐藏了整个数据结构，防止外界看到任何有关IMPL的成员变量
// ============================================================================
struct MemTable::Impl {
    //直接放skiplist即可，额外加两个数据容量限制和当前容量大小
    SkipList<std::string, std::string> skiplist;
    size_t memory_limit;
    size_t approx_memory;
    //构造函数，当前容量默认为0
    Impl(size_t limit) : memory_limit(limit), approx_memory(0) {}
};

// ============================================================================
// Iterator — PIMPL：头文件暴露接口，这里隐藏 SkipList 迭代器
// ============================================================================
struct MemTable::Iterator::IterImpl {
    SkipList<std::string, std::string>::Iterator it;

    explicit IterImpl(const SkipList<std::string, std::string>* sl)
        : it(sl) {}
};
//构造函数，创建一个空的迭代器impl,另一个是转移迭代器
MemTable::Iterator::Iterator() : impl_(nullptr) {}
MemTable::Iterator::Iterator(std::unique_ptr<IterImpl> impl)
    : impl_(std::move(impl)) {}

// 析构函数、移动构造/赋值必须在 .cpp 中定义
// 因为 std::unique_ptr 的 deleter 需要看到 IterImpl 的完整类型
// 如果在头文件中隐式生成 → static_assert(sizeof(Tp)>0) 编译错误
MemTable::Iterator::~Iterator() = default;
MemTable::Iterator::Iterator(Iterator&&) noexcept = default;
MemTable::Iterator& MemTable::Iterator::operator=(Iterator&&) noexcept = default;
//下面的函数都是直接套用的skip_list的函数
bool MemTable::Iterator::valid() const {
    return impl_ && impl_->it.valid();
}

void MemTable::Iterator::next() {
    if (impl_) impl_->it.next();
}

void MemTable::Iterator::seek(const std::string& key) {
    if (impl_) impl_->it.seek(key);
}

std::string MemTable::Iterator::key() const {
    return impl_ ? impl_->it.key() : std::string{};
}

std::string MemTable::Iterator::value() const {
    return impl_ ? impl_->it.value() : std::string{};
}

// ============================================================================
// MemTable 构造与析构
// ============================================================================
MemTable::MemTable(size_t memory_limit)
    : impl_(std::make_unique<Impl>(memory_limit))
{}

MemTable::~MemTable() = default;  // unique_ptr 自动释放 Impl

// ============================================================================
// 写操作
// ============================================================================
void MemTable::put(const std::string& key, const std::string& value) {
    // 在skiplist的put中已经处理了key存在的情况，为什么还要检查一次呢？
    // 因为put要计算内存变动，直接put是没问题，但是无法处理内存变动
    std::string old_val;
    bool existed = impl_->skiplist.get(key, old_val);
    //先写入再计算approx_memory
    impl_->skiplist.put(key, value);

    if (!existed) {
        // 新增：估算 key + value + 指针开销
        impl_->approx_memory += key.size() + value.size() + sizeof(void*) * 8;
    } else {
        // 更新：只算 value 的差值
        impl_->approx_memory -= old_val.size();
        impl_->approx_memory += value.size();
    }
}

void MemTable::remove(const std::string& key) {
    // 删除 = 写入墓碑值
    // 这样在刷盘时墓碑也会写入 SSTable
    put(key, TOMBSTONE);
}

// ============================================================================
// 读操作
// ============================================================================
bool MemTable::get(const std::string& key, std::string& value) const {
    std::string raw;
    //get_raw若为空则说明不存在
    if (!get_raw(key, raw)) {
        return false;
    }
    //若为墓碑值也是语义上的不存在
    if (raw == TOMBSTONE) {
        return false;       // key 存在但已被删除（墓碑）
    }
    value = raw;
    return true;
}

bool MemTable::get_raw(const std::string& key, std::string& value) const {
    //直接套用skip_list的get方法
    return impl_->skiplist.get(key, value);
}

// ============================================================================
// 遍历
// ============================================================================
MemTable::Iterator MemTable::begin() const {
    // 创建一个 IterImpl，包装底层 SkipList 的迭代器
    auto iter_impl = std::make_unique<Iterator::IterImpl>(&impl_->skiplist);
    return Iterator(std::move(iter_impl));
}

// ============================================================================
// 状态
// ============================================================================
size_t MemTable::size() const {
    return impl_->skiplist.size();
}

size_t MemTable::memory_used() const {
    return impl_->approx_memory;
}

bool MemTable::is_full() const {
    return impl_->approx_memory >= impl_->memory_limit;
}

} // namespace lsm
