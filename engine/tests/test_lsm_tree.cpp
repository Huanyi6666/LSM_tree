// LSMTree 集成测试
#include "lsm_tree.h"
#include <cassert>
#include <cstdio>
#include <iostream>
#include <string>

// 小 memtable limit 迫使频繁刷盘，测试多 SSTable 的场景
#define TEST(name) void test_##name()
#define RUN(name) do { \
    std::cout << "  Running " #name "... "; \
    test_##name(); \
    std::cout << "PASSED" << std::endl; \
} while(0)

// 清理测试数据
void clean_data_dir() {
    std::system("rmdir /s /q lsm_data 2> nul");
}

TEST(basic_put_get) {
    clean_data_dir();
    lsm::LSMTree db("lsm_data", 1 * 1024 * 1024);  // 1MB memtable

    db.put("hello", "world");
    db.put("number", "42");

    std::string val;
    assert(db.get("hello", val) && val == "world");
    assert(db.get("number", val) && val == "42");
    assert(!db.get("nonexistent", val));

    clean_data_dir();
}

TEST(remove_and_tombstone) {
    clean_data_dir();
    lsm::LSMTree db("lsm_data", 1 * 1024 * 1024);

    db.put("alice", "data1");
    db.remove("alice");

    std::string val;
    assert(!db.get("alice", val));  // 应该找不到（被墓碑遮盖）

    // 删除不存在的 key 也不会出错
    db.remove("nobody");
    assert(!db.get("nobody", val));

    clean_data_dir();
}

TEST(memtable_flush) {
    clean_data_dir();
    // 设置极小的 memtable (50 bytes)，确保几次写入就触发刷盘
    lsm::LSMTree db("lsm_data", 50);

    // 写几条数据，每条大约 10-20 bytes → 3-4条就满了
    db.put("a", "1");
    db.put("b", "2");
    db.put("c", "3");
    db.put("d", "4");

    // 应该已经触发过刷盘了
    assert(db.sstable_count() >= 1);

    // 这些数据仍然可读
    std::string val;
    assert(db.get("a", val) && val == "1");
    assert(db.get("b", val) && val == "2");
    assert(db.get("c", val) && val == "3");
    assert(db.get("d", val) && val == "4");

    clean_data_dir();
}

TEST(multi_sstable_read) {
    clean_data_dir();
    // 每 50 字节刷一次盘，写入 100 条数据，会产生多个 SSTable
    lsm::LSMTree db("lsm_data", 50);

    const int N = 100;
    for (int i = 0; i < N; ++i) {
        db.put("key_" + std::to_string(i), "val_" + std::to_string(i));
    }

    // 确保产生了多个 SSTable
    assert(db.sstable_count() >= 2);

    // 随机抽查
    std::string val;
    assert(db.get("key_0", val) && val == "val_0");
    assert(db.get("key_50", val) && val == "val_50");
    assert(db.get("key_99", val) && val == "val_99");

    clean_data_dir();
}

TEST(overwrite_across_flushes) {
    clean_data_dir();
    lsm::LSMTree db("lsm_data", 50);

    // 插入 key1 → 触发刷盘 → 更新 key1 → 触发刷盘
    db.put("key1", "version1");
    db.put("fill1", std::string(30, 'x'));  // 撑满 memtable 触发刷盘
    db.put("fill2", std::string(30, 'x'));

    // 现在 key1="version1" 在某个 SSTable 中，MemTable 中可能有 fill 数据
    db.put("key1", "version2");  // 更新 key1

    std::string val;
    assert(db.get("key1", val) && val == "version2");  // 应该拿到最新版本

    clean_data_dir();
}

TEST(delete_across_flushes) {
    clean_data_dir();
    lsm::LSMTree db("lsm_data", 50);

    // 写入 key1 → 刷盘
    db.put("deleteme", "important_data");
    db.put("filler", std::string(50, 'x'));  // 触发刷盘

    // 确认存在
    std::string val;
    assert(db.get("deleteme", val) && val == "important_data");

    // 删除
    db.remove("deleteme");
    db.put("filler2", std::string(50, 'x'));  // 触发刷盘（墓碑也刷进去了）

    // 现在 deleteme 在 SSTable[1] 中有值，SSTable[0] 中有墓碑
    assert(!db.get("deleteme", val));  // 墓碑应遮盖旧值

    clean_data_dir();
}

TEST(explicit_flush) {
    clean_data_dir();
    lsm::LSMTree db("lsm_data", 10 * 1024 * 1024);  // 10MB，不会自动刷

    db.put("data", "still_in_memtable");
    assert(db.sstable_count() == 0);

    db.flush();
    assert(db.sstable_count() == 1);

    // flush 后数据仍在
    std::string val;
    assert(db.get("data", val) && val == "still_in_memtable");

    // 新写入去新 MemTable
    db.put("after_flush", "new_data");
    assert(db.sstable_count() == 1);  // 还没触发新的刷盘
    assert(db.get("after_flush", val) && val == "new_data");

    clean_data_dir();
}

int main() {
    std::cout << "=== LSMTree Integration Tests ===" << std::endl;

    RUN(basic_put_get);
    RUN(remove_and_tombstone);
    RUN(memtable_flush);
    RUN(multi_sstable_read);
    RUN(overwrite_across_flushes);
    RUN(delete_across_flushes);
    RUN(explicit_flush);

    std::cout << "\nAll tests passed!" << std::endl;
    return 0;
}
