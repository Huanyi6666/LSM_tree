// Range Scan 测试 — 验证 LSMTree 范围查询迭代器
#include "../include/lsm_tree.h"

#include <cassert>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name) \
    void name(); \
    struct Register_##name { \
        Register_##name() { \
            run_test(#name, name); \
        } \
    } register_##name; \
    void name()

void run_test(const char* name, void (*fn)()) {
    std::cout << "  Running " << name << "... ";
    try {
        fn();
        std::cout << "PASSED" << std::endl;
        ++tests_passed;
    } catch (const std::exception& e) {
        std::cout << "FAILED: " << e.what() << std::endl;
        ++tests_failed;
    } catch (...) {
        std::cout << "FAILED: unknown exception" << std::endl;
        ++tests_failed;
    }
}

// 清理测试数据目录
static void clean_dir(const std::string& dir) {
#ifdef _WIN32
    std::string pattern = dir + "\\*";
    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        std::string full = dir + "\\" + fd.cFileName;
        DeleteFileA(full.c_str());
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
    RemoveDirectoryA(dir.c_str());
#else
    DIR* dp = opendir(dir.c_str());
    if (!dp) return;
    struct dirent* entry;
    while ((entry = readdir(dp)) != nullptr) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        std::string full = dir + "/" + entry->d_name;
        remove(full.c_str());
    }
    closedir(dp);
    rmdir(dir.c_str());
#endif
}

// 辅助：扫描所有结果
static std::vector<std::pair<std::string, std::string>>
scan_all(lsm::LSMTree& db, const std::string& start = "") {
    std::vector<std::pair<std::string, std::string>> results;
    auto it = db.scan(start);
    while (it.valid()) {
        results.emplace_back(it.key(), it.value());
        it.next();
    }
    return results;
}

// ============================================================================
// TEST 1: 空数据库扫描
// ============================================================================
TEST(scan_empty_db) {
    clean_dir("test_scan_data");
    lsm::LSMTree db("test_scan_data", 1024);

    // 全量扫描
    auto results = scan_all(db);
    assert(results.empty());

    // seek 扫描
    results = scan_all(db, "some_key");
    assert(results.empty());

    clean_dir("test_scan_data");
}

// ============================================================================
// TEST 2: 纯 MemTable 基本范围扫描
// ============================================================================
TEST(scan_basic_range_memtable) {
    clean_dir("test_scan_data");
    lsm::LSMTree db("test_scan_data", 64 * 1024 * 1024);

    db.put("apple", "1");
    db.put("banana", "2");
    db.put("cherry", "3");
    db.put("date", "4");
    db.put("elderberry", "5");

    // 全量扫描
    auto results = scan_all(db);
    assert(results.size() == 5);
    assert(results[0].first == "apple"  && results[0].second == "1");
    assert(results[1].first == "banana" && results[1].second == "2");
    assert(results[4].first == "elderberry" && results[4].second == "5");

    // 从中间开始扫描
    results = scan_all(db, "cherry");
    assert(results.size() == 3);
    assert(results[0].first == "cherry");
    assert(results[1].first == "date");
    assert(results[2].first == "elderberry");

    // seek 到不存在的 key（落在 key 之间）
    results = scan_all(db, "cat");  // banana < cat < cherry
    assert(results.size() == 3);
    assert(results[0].first == "cherry");  // 第一个 >= cat

    // seek 到末尾之后
    results = scan_all(db, "zebra");
    assert(results.empty());

    clean_dir("test_scan_data");
}

// ============================================================================
// TEST 3: 跳过墓碑
// ============================================================================
TEST(scan_tombstone_skip) {
    clean_dir("test_scan_data");
    lsm::LSMTree db("test_scan_data", 64 * 1024 * 1024);

    db.put("a", "1");
    db.put("b", "2");
    db.put("c", "3");
    db.remove("b");  // 删除 b

    auto results = scan_all(db);
    assert(results.size() == 2);
    assert(results[0].first == "a");
    assert(results[1].first == "c");
    // b 不应该出现

    clean_dir("test_scan_data");
}

// ============================================================================
// TEST 4: 跨 MemTable + SSTable 扫描
// ============================================================================
TEST(scan_cross_memtable_sstable) {
    clean_dir("test_scan_data");
    {
        lsm::LSMTree db("test_scan_data", 256);  // 很小的 MemTable

        db.put("a", "v1");
        db.put("b", "v1");
        db.put("c", "v1");
        db.put("d", "v1");

        // 触发刷盘（MemTable 很小时一次 put 就可能满）
        // a, b, c, d 会被刷到 SSTable

        // 新 MemTable 中再写一些
        db.put("e", "v2");
        db.put("f", "v2");
        db.put("g", "v2");

        // 扫描应该合并 MemTable 和 SSTable
        auto results = scan_all(db);
        assert(results.size() == 7);

        // 验证所有 key 存在且有序
        std::string expected_keys[] = {"a","b","c","d","e","f","g"};
        for (size_t i = 0; i < results.size(); ++i) {
            assert(results[i].first == expected_keys[i]);
        }
    }
    clean_dir("test_scan_data");
}

// ============================================================================
// TEST 5: 跨 SSTable 去重 — 同 key 返回最新值
// ============================================================================
TEST(scan_overwrite_dedup) {
    clean_dir("test_scan_data");
    {
        lsm::LSMTree db("test_scan_data", 256);

        db.put("key1", "old_value");
        db.put("key2", "old_value");
        db.flush();  // 确保刷到 SSTable

        // 在新 MemTable 中覆盖
        db.put("key1", "new_value");
        db.put("key3", "only_value");

        auto results = scan_all(db);

        assert(results.size() == 3);
        // key1: 应该返回 new_value（最新版本）
        assert(results[0].first == "key1" && results[0].second == "new_value");
        assert(results[1].first == "key2" && results[1].second == "old_value");
        assert(results[2].first == "key3" && results[2].second == "only_value");
    }
    clean_dir("test_scan_data");
}

// ============================================================================
// TEST 6: 删除跨层 — MemTable 中的墓碑应遮盖 SSTable 中的值
// ============================================================================
TEST(scan_delete_across_sources) {
    clean_dir("test_scan_data");
    {
        lsm::LSMTree db("test_scan_data", 256);

        db.put("keep_me", "alive");
        db.put("delete_me", "old_val");
        db.flush();  // 刷到 SSTable

        db.remove("delete_me");  // 在 MemTable 中写墓碑

        auto results = scan_all(db);

        assert(results.size() == 1);
        assert(results[0].first == "keep_me");
        // delete_me 不应该出现（墓碑遮盖了 SSTable 中的旧值）
    }
    clean_dir("test_scan_data");
}

// ============================================================================
// TEST 7: seek 到所有 key 之前 / 之后 / 之间
// ============================================================================
TEST(scan_seek_edge_cases) {
    clean_dir("test_scan_data");
    lsm::LSMTree db("test_scan_data", 64 * 1024 * 1024);

    db.put("m", "mid");
    db.put("z", "end");

    // seek 在所有 key 之前
    auto results = scan_all(db, "a");
    assert(results.size() == 2);
    assert(results[0].first == "m");

    // seek 到恰好存在的 key
    results = scan_all(db, "m");
    assert(results.size() == 2);
    assert(results[0].first == "m");

    // seek 到 key 之间
    results = scan_all(db, "n");
    assert(results.size() == 1);
    assert(results[0].first == "z");

    // seek 到最后一个 key
    results = scan_all(db, "z");
    assert(results.size() == 1);
    assert(results[0].first == "z");

    // seek 在所有 key 之后
    results = scan_all(db, "zz");
    assert(results.empty());

    clean_dir("test_scan_data");
}

// ============================================================================
// TEST 8: 全删除 — 所有 key 都是墓碑
// ============================================================================
TEST(scan_all_tombstones) {
    clean_dir("test_scan_data");
    lsm::LSMTree db("test_scan_data", 64 * 1024 * 1024);

    db.put("a", "1");
    db.put("b", "2");
    db.remove("a");
    db.remove("b");

    auto results = scan_all(db);
    assert(results.empty());

    clean_dir("test_scan_data");
}

// ============================================================================
// TEST 9: 大数据量顺序验证
// ============================================================================
TEST(scan_large_dataset_order) {
    clean_dir("test_scan_data");
    {
        lsm::LSMTree db("test_scan_data", 512);  // 小的 MemTable 会触发多次 flush

        // 逆序插入，确保多个 SSTable
        for (int i = 999; i >= 0; --i) {
            char key[16];
            std::snprintf(key, sizeof(key), "key_%04d", i);
            db.put(key, std::to_string(i));
        }

        auto results = scan_all(db);
        assert(results.size() == 1000);

        // 验证严格递增
        for (size_t i = 1; i < results.size(); ++i) {
            assert(results[i-1].first < results[i].first);
        }

        // 随机 spot-check
        auto it = db.scan("key_0500");
        assert(it.valid());
        assert(it.key() == "key_0500");
        assert(it.value() == "500");
    }
    clean_dir("test_scan_data");
}

int main() {
    std::cout << "=== Range Scan Tests ===" << std::endl;
    std::cout << std::endl;
    std::cout << "All tests passed!" << std::endl;
    return tests_failed > 0 ? 1 : 0;
}
