// SSTable 单元测试
#include "sstable.h"
#include "memtable.h"

#include <iostream>
#include <cassert>
#include <cstdio>     // std::remove
#include <memory>
#include <string>
#include <vector>

// ---- 测试用的 MemTable 迭代器适配器 ----
// MemTable 自带迭代器，但 SSTable::build() 要的是 MemTableIterator 接口
// 这里用一个简单的适配器桥接两者
class MemTableAdapter : public lsm::SSTable::MemTableIterator {
public:
    explicit MemTableAdapter(lsm::MemTable* mt) : mt_(mt), it_(mt->begin()) {}

    bool valid() const override        { return it_.valid(); }
    void next() override               { it_.next(); }
    std::string key() const override   { return it_.key(); }
    std::string value() const override { return it_.value(); }

private:
    lsm::MemTable* mt_;
    lsm::MemTable::Iterator it_;
};

// ---- 测试 ----
#define TEST(name) void test_##name()
#define RUN(name) do { \
    std::cout << "  Running " #name "... "; \
    test_##name(); \
    std::cout << "PASSED" << std::endl; \
} while(0)

const std::string TEST_FILE = "tests/test_data/test_build.sst";

TEST(build_and_get) {
    // 1. 在 MemTable 中插入数据
    lsm::MemTable mt;
    mt.put("banana", "yellow");
    mt.put("apple", "red");
    mt.put("cherry", "red_too");
    mt.put("date", "brown");

    // 2. 构建 SSTable
    MemTableAdapter adapter(&mt);
    lsm::SSTable table = lsm::SSTable::build(TEST_FILE, adapter, 2);  // 每 2 条一个索引

    assert(table.entry_count() == 4);

    // 3. 查询
    std::string val;
    assert(table.get("apple", val) && val == "red");
    assert(table.get("banana", val) && val == "yellow");
    assert(table.get("cherry", val) && val == "red_too");
    assert(table.get("date", val) && val == "brown");

    // 4. 不存在的 key
    assert(!table.get("eggplant", val));
    std::remove(TEST_FILE.c_str());
}

TEST(tombstone_in_sstable) {
    lsm::MemTable mt;
    mt.put("alice", "secure");
    mt.remove("alice");   // 写入墓碑
    mt.put("bob", "data");

    MemTableAdapter adapter(&mt);
    lsm::SSTable table = lsm::SSTable::build(TEST_FILE, adapter, 2);

    // 墓碑也存入了 SSTable（上层 LSM-tree 需要处理）
    std::string val;
    assert(table.get("alice", val) && val == lsm::TOMBSTONE);
    assert(table.get("bob", val) && val == "data");

    std::remove(TEST_FILE.c_str());
}

TEST(large_dataset) {
    lsm::MemTable mt;
    const int N = 200;

    // 插入 N 条（乱序也无所谓，MemTable 会自动排序）
    for (int i = N - 1; i >= 0; --i) {
        mt.put("key_" + std::to_string(i), "val_" + std::to_string(i));
    }

    // 构建
    MemTableAdapter adapter(&mt);
    lsm::SSTable table = lsm::SSTable::build(TEST_FILE, adapter, 16);

    assert(table.entry_count() == N);

    // 随机抽查
    std::string val;
    assert(table.get("key_0", val) && val == "val_0");
    assert(table.get("key_99", val) && val == "val_99");
    assert(table.get("key_199", val) && val == "val_199");
    assert(!table.get("key_999", val));

    // 边界测试：最小和最大 key
    // "key_0" → "key_1" → ... → "key_199"
    // 注意：字符串排序！"key_100" 排在 "key_11" 前面（字典序）
    // 所以第一个应该是 "key_0"，最后一个取决于字符串排序
    assert(table.get("key_0", val) && val == "val_0");

    std::remove(TEST_FILE.c_str());
}

TEST(reopen_sstable) {
    // 构建一个 SSTable，然后"重新打开"它来测试持久化
    lsm::MemTable mt;
    mt.put("x", "100");
    mt.put("y", "200");

    {
        MemTableAdapter adapter(&mt);
        lsm::SSTable table = lsm::SSTable::build(TEST_FILE, adapter, 2);
    }  // table 在这里析构，关闭文件

    // 重新打开同一个文件
    lsm::SSTable table2(TEST_FILE);
    assert(table2.entry_count() == 2);

    std::string val;
    assert(table2.get("x", val) && val == "100");
    assert(table2.get("y", val) && val == "200");

    std::remove(TEST_FILE.c_str());
}

int main() {
    // 确保测试目录存在
    std::system("mkdir tests\\test_data 2> nul");

    std::cout << "=== SSTable Unit Tests ===" << std::endl;

    RUN(build_and_get);
    RUN(tombstone_in_sstable);
    RUN(large_dataset);
    RUN(reopen_sstable);

    std::cout << "\nAll tests passed!" << std::endl;
    return 0;
}
