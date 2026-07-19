// MemTable 单元测试
#include "memtable.h"
#include <iostream>
#include <cassert>

#define TEST(name) void test_##name()
#define RUN(name) do { \
    std::cout << "  Running " #name "... "; \
    test_##name(); \
    std::cout << "PASSED" << std::endl; \
} while(0)

TEST(put_and_get) {
    lsm::MemTable mt;
    mt.put("alice", "100");
    mt.put("bob", "200");

    std::string val;
    assert(mt.get("alice", val) && val == "100");
    assert(mt.get("bob", val) && val == "200");
    assert(!mt.get("charlie", val));  // 不存在
    assert(mt.size() == 2);
}

TEST(overwrite) {
    lsm::MemTable mt;
    mt.put("key1", "old");
    mt.put("key1", "new");

    std::string val;
    assert(mt.get("key1", val) && val == "new");
    assert(mt.size() == 1);
}

TEST(tombstone) {
    lsm::MemTable mt;
    mt.put("alice", "value");
    mt.put("bob", "value2");

    // 删除 alice
    mt.remove("alice");

    std::string val;
    assert(!mt.get("alice", val));   // 墓碑 → 视为不存在
    assert(mt.get("bob", val) && val == "value2");  // bob 不受影响
    assert(mt.size() == 2);          // 墓碑也算一个条目
}

TEST(iterator_includes_tombstones) {
    // 迭代器遍历应该包括墓碑（因为刷盘时需要写入墓碑）
    lsm::MemTable mt;
    mt.put("a", "1");
    mt.put("b", "2");
    mt.remove("b");  // b → 墓碑
    mt.put("c", "3");

    auto it = mt.begin();
    int count = 0;
    bool saw_tombstone = false;

    while (it.valid()) {
        if (it.value() == lsm::TOMBSTONE) {
            saw_tombstone = true;
            assert(it.key() == "b");
        }
        it.next();
        ++count;
    }
    assert(count == 3);
    assert(saw_tombstone);  // 墓碑必须出现在迭代中
}

TEST(memory_tracking) {
    lsm::MemTable mt(1024);  // 1KB 上限
    assert(mt.memory_used() == 0);
    assert(!mt.is_full());

    // 插入一些数据
    mt.put("key1", std::string(500, 'x'));  // ~500 bytes
    assert(mt.memory_used() > 400 && mt.memory_used() < 600);

    mt.put("key2", std::string(600, 'y'));
    assert(mt.is_full());  // 超过 1KB
}

TEST(empty_memtable) {
    lsm::MemTable mt;
    assert(mt.size() == 0);

    auto it = mt.begin();
    assert(!it.valid());  // 空表的迭代器无效
}

int main() {
    std::cout << "=== MemTable Unit Tests ===" << std::endl;

    RUN(put_and_get);
    RUN(overwrite);
    RUN(tombstone);
    RUN(iterator_includes_tombstones);
    RUN(memory_tracking);
    RUN(empty_memtable);

    std::cout << "\nAll tests passed!" << std::endl;
    return 0;
}
