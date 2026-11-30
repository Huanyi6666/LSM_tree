// Compaction 单元测试
#include "lsm_tree.h"
#include "memtable.h"   // TOMBSTONE

#include <cassert>
#include <cstdio>
#include <iostream>
#include <string>

#define TEST(name) void test_##name()
#define RUN(name) do { \
    std::cout << "  Running " #name "... "; \
    test_##name(); \
    std::cout << "PASSED" << std::endl; \
} while(0)

const std::string DATA_DIR = "tests/test_data/compact_db";

void clean() {
#ifdef _WIN32
    std::system("rmdir /s /q tests\\test_data\\compact_db 2> nul");
#else
    std::system("rm -rf tests/test_data/compact_db 2> /dev/null");
#endif
}

// ============================================================================
// 基础测试：两个 SSTable 合并后数据完整
// ============================================================================
TEST(two_sstable_merge) {
    clean();

    // 第一批写入 → flush
    {
        lsm::LSMTree db(DATA_DIR, 10 * 1024 * 1024);
        db.put("alpha", "1");
        db.put("beta",  "2");
        db.flush();
        assert(db.sstable_count() == 1);
    }

    // 第二批写入 → flush（产生第二个 SSTable）
    {
        lsm::LSMTree db(DATA_DIR, 10 * 1024 * 1024);
        db.put("gamma", "3");
        db.put("delta", "4");
        db.flush();
        assert(db.sstable_count() == 2);
    }

    // Compaction → 两个 SSTable 合为一个
    {
        lsm::LSMTree db(DATA_DIR, 10 * 1024 * 1024);
        size_t count = db.compact();
        assert(count == 1);
        assert(db.sstable_count() == 1);

        std::string val;
        assert(db.get("alpha", val) && val == "1");
        assert(db.get("beta",  val) && val == "2");
        assert(db.get("gamma", val) && val == "3");
        assert(db.get("delta", val) && val == "4");
        assert(!db.get("nonexist", val));
    }

    clean();
}

// ============================================================================
// 去重：同一 key 在多个 SSTable 中 → 只保留最新版本
// ============================================================================
TEST(deduplication_across_sstables) {
    clean();

    {
        lsm::LSMTree db(DATA_DIR, 10 * 1024 * 1024);
        db.put("user", "version1");
        db.flush();

        db.put("user", "version2");
        db.flush();

        db.put("user", "version3");
        db.flush();

        assert(db.sstable_count() == 3);

        // Compact 后只剩 1 个 SSTable，且值为最新版本
        db.compact();
        assert(db.sstable_count() == 1);

        std::string val;
        assert(db.get("user", val) && val == "version3");
    }

    // 重新打开验证持久化
    {
        lsm::LSMTree db(DATA_DIR, 10 * 1024 * 1024);
        std::string val;
        assert(db.get("user", val) && val == "version3");
    }

    clean();
}

// ============================================================================
// 墓碑清理：删除操作的墓碑在 Compaction 后消失
// ============================================================================
TEST(tombstone_cleanup) {
    clean();

    {
        lsm::LSMTree db(DATA_DIR, 10 * 1024 * 1024);
        db.put("alice", "data");
        db.flush();                       // SSTable[1]: alice = "data"

        db.remove("alice");               // SSTable[0]: alice = TOMBSTONE
        db.flush();

        assert(db.sstable_count() == 2);

        // Compaction 前，墓碑遮盖旧值
        std::string val;
        assert(!db.get("alice", val));

        // Compaction 后，墓碑被清除，alice 完全消失
        db.compact();
        assert(db.sstable_count() <= 1);  // 可能为 0（纯墓碑时全部清除）

        assert(!db.get("alice", val));
    }

    // 重新打开验证
    {
        lsm::LSMTree db(DATA_DIR, 10 * 1024 * 1024);
        std::string val;
        assert(!db.get("alice", val));
    }

    clean();
}

// ============================================================================
// 边界：空的 DB（没有 SSTable）→ compact 是空操作
// ============================================================================
TEST(compact_empty_db) {
    clean();

    lsm::LSMTree db(DATA_DIR, 10 * 1024 * 1024);
    assert(db.sstable_count() == 0);

    size_t count = db.compact();
    assert(count == 0);
    assert(db.sstable_count() == 0);

    clean();
}

// ============================================================================
// 边界：只有一个 SSTable → compact 是空操作
// ============================================================================
TEST(compact_single_sstable) {
    clean();

    lsm::LSMTree db(DATA_DIR, 10 * 1024 * 1024);
    db.put("only", "one");
    db.flush();
    assert(db.sstable_count() == 1);

    size_t count = db.compact();
    assert(count == 1);  // 保持不变
    assert(db.sstable_count() == 1);

    std::string val;
    assert(db.get("only", val) && val == "one");

    clean();
}

// ============================================================================
// 压力：大量写入 → 多个 SSTable → Compaction 归并为一个
// ============================================================================
TEST(many_sstables_compact_to_one) {
    clean();

    const int N = 200;

    {
        lsm::LSMTree db(DATA_DIR, 50);  // 极小 memtable，频繁刷盘

        for (int i = 0; i < N; ++i) {
            db.put("key_" + std::to_string(i), "val_" + std::to_string(i));
        }

        // 确保产生了多个 SSTable
        size_t before = db.sstable_count();
        assert(before >= 4);  // 200 条 × ~15 bytes/key ≈ 3000 bytes → 50 byte limit → 很多次 flush

        db.compact();
        assert(db.sstable_count() == 1);

        // 验证所有数据
        std::string val;
        for (int i = 0; i < N; ++i) {
            assert(db.get("key_" + std::to_string(i), val));
            assert(val == "val_" + std::to_string(i));
        }
    }

    // 重新打开验证持久化
    {
        lsm::LSMTree db(DATA_DIR, 50);
        std::string val;
        for (int i = 0; i < N; ++i) {
            assert(db.get("key_" + std::to_string(i), val));
            assert(val == "val_" + std::to_string(i));
        }
    }

    clean();
}

int main() {
    std::system("mkdir tests\\test_data 2> nul");

    std::cout << "=== Compaction Tests ===" << std::endl;

    RUN(two_sstable_merge);
    RUN(deduplication_across_sstables);
    RUN(tombstone_cleanup);
    RUN(compact_empty_db);
    RUN(compact_single_sstable);
    RUN(many_sstables_compact_to_one);

    std::cout << "\nAll tests passed!" << std::endl;
    return 0;
}
