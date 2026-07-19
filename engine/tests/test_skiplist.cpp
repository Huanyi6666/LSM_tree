// SkipList 单元测试 — 验证基本操作的逻辑正确性
#include "../include/skiplist.h"
#include <iostream>
#include <cassert>
#include <string>

// 简单的测试框架：断言通过则静默，失败则打印并中止
#define TEST(name) void test_##name()
#define RUN(name) do { \
    std::cout << "  Running " #name "... "; \
    test_##name(); \
    std::cout << "PASSED" << std::endl; \
} while(0)

// ============================================================================
// 测试用例
// ============================================================================

TEST(put_and_get) {
    SkipList<std::string, int> sl;
    sl.put("alice", 100);
    sl.put("bob", 200);
    sl.put("charlie", 300);

    int val;
    assert(sl.get("alice", val) && val == 100);
    assert(sl.get("bob", val) && val == 200);
    assert(sl.get("charlie", val) && val == 300);
    assert(!sl.get("dave", val));  // 不存在的 key
    assert(sl.size() == 3);
}

TEST(update_existing) {
    SkipList<std::string, int> sl;
    sl.put("alice", 100);
    sl.put("alice", 999);  // 更新

    int val;
    assert(sl.get("alice", val) && val == 999);
    assert(sl.size() == 1);  // size 不应变化
}

TEST(remove_key) {
    SkipList<int, std::string> sl;
    sl.put(1, "one");
    sl.put(2, "two");
    sl.put(3, "three");

    assert(sl.remove(2));
    assert(sl.size() == 2);
    std::string val;
    assert(!sl.get(2, val));         // 已删除
    assert(sl.get(1, val) && val == "one");   // 其他不受影响
    assert(sl.get(3, val) && val == "three");
    assert(!sl.remove(999));         // 删除不存在的
}

TEST(contains) {
    SkipList<int, int> sl;
    assert(!sl.contains(0));

    sl.put(5, 50);
    assert(sl.contains(5));
    assert(!sl.contains(3));
}

TEST(iterator_order) {
    SkipList<int, std::string> sl;

    // 乱序插入，迭代器应返回有序结果
    sl.put(5, "five");
    sl.put(1, "one");
    sl.put(3, "three");
    sl.put(2, "two");
    sl.put(4, "four");

    SkipList<int, std::string>::Iterator it(&sl);
    int expected[] = {1, 2, 3, 4, 5};
    int i = 0;
    while (it.valid()) {
        assert(it.key() == expected[i]);
        assert(i < 5);
        it.next();
        ++i;
    }
    assert(i == 5);
}

TEST(empty_list) {
    SkipList<std::string, int> sl;
    assert(sl.empty());
    assert(sl.size() == 0);

    int val;
    assert(!sl.get("anything", val));
    assert(!sl.remove("anything"));
}

TEST(large_insert) {
    // 插入较多数据（1000 条），验证结构稳定性
    SkipList<int, int> sl;
    const int N = 1000;

    for (int i = 0; i < N; ++i) {
        sl.put(i, i * 10);
    }
    assert(sl.size() == N);

    // 随机查询
    int val;
    assert(sl.get(0, val) && val == 0);
    assert(sl.get(N / 2, val) && val == (N / 2) * 10);
    assert(sl.get(N - 1, val) && val == (N - 1) * 10);

    // 验证迭代器给出全部 N 个元素且有序
    SkipList<int, int>::Iterator it(&sl);
    int count = 0;
    int prev = -1;
    while (it.valid()) {
        assert(it.key() > prev);  // 严格有序
        prev = it.key();
        it.next();
        ++count;
    }
    assert(count == N);
}

// ============================================================================
int main() {
    std::cout << "=== SkipList Unit Tests ===" << std::endl;

    RUN(put_and_get);
    RUN(update_existing);
    RUN(remove_key);
    RUN(contains);
    RUN(iterator_order);
    RUN(empty_list);
    RUN(large_insert);

    std::cout << "\nAll tests passed!" << std::endl;
    return 0;
}
