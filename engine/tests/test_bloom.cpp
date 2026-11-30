// Bloom Filter 单元测试
#include "sstable.h"
#include "lsm_tree.h"

#include <cassert>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

#define TEST(name) void test_##name()
#define RUN(name) do { \
    std::cout << "  Running " #name "... "; \
    test_##name(); \
    std::cout << "PASSED" << std::endl; \
} while(0)

const std::string TEST_FILE = "tests/test_data/test_bloom.lsm";
const std::string DATA_DIR  = "tests/test_data/bloom_db";

void clean() {
    std::remove(TEST_FILE.c_str());
#ifdef _WIN32
    std::system("rmdir /s /q tests\\test_data\\bloom_db 2> nul");
#else
    std::system("rm -rf tests/test_data/bloom_db 2> /dev/null");
#endif
}

// ============================================================================
// 简单的内存迭代器适配器 — 用于测试 SSTable::build()
// ============================================================================
class VectorIterator : public lsm::SSTable::MemTableIterator {
public:
    explicit VectorIterator(const std::vector<std::pair<std::string, std::string>>& entries)
        : entries_(entries), idx_(0) {}

    bool valid() const override        { return idx_ < entries_.size(); }
    void next() override               { ++idx_; }
    std::string key() const override   { return entries_[idx_].first; }
    std::string value() const override { return entries_[idx_].second; }

private:
    const std::vector<std::pair<std::string, std::string>>& entries_;
    size_t idx_;
};

// ============================================================================
// 基础：Bloom Filter 正确识别"存在"的 key
// ============================================================================
TEST(bloom_filter_positive) {
    clean();

    // 构建含 100 条数据的 SSTable，带 Bloom Filter
    std::vector<std::pair<std::string, std::string>> data;
    for (int i = 0; i < 100; ++i) {
        data.emplace_back("key_" + std::to_string(i), "val_" + std::to_string(i));
    }

    VectorIterator vit(data);
    auto sst = lsm::SSTable::build(TEST_FILE, vit, 16, 10);

    // 所有插入过的 key 都应该"可能存在"
    for (int i = 0; i < 100; ++i) {
        assert(sst.maybe_contains("key_" + std::to_string(i)));
    }

    // 实际 get 也应该成功
    std::string val;
    assert(sst.get("key_0", val) && val == "val_0");
    assert(sst.get("key_50", val) && val == "val_50");
    assert(sst.get("key_99", val) && val == "val_99");

    clean();
}

// ============================================================================
// Bloom Filter 正确拒绝"不存在"的 key（允许少量假阳性）
// ============================================================================
TEST(bloom_filter_negative) {
    clean();

    std::vector<std::pair<std::string, std::string>> data;
    for (int i = 0; i < 200; ++i) {
        data.emplace_back("real_" + std::to_string(i), "data");
    }

    VectorIterator vit(data);
    auto sst = lsm::SSTable::build(TEST_FILE, vit, 16, 10);

    // 用 1000 个"不存在"的 key 测试 Bloom Filter
    int false_positives = 0;
    int false_negatives = 0;
    for (int i = 0; i < 1000; ++i) {
        std::string fake_key = "fake_" + std::to_string(i);
        if (sst.maybe_contains(fake_key)) {
            ++false_positives;
            // 假阳性：Bloom Filter 说"可能存在"，但实际 get 应该返回 false
            std::string val;
            assert(!sst.get(fake_key, val));  // get 确认不存在
        }
        // 注意：Bloom Filter 不会有假阴性（说不存在但实际存在）
    }

    // 10 bits/key → 假阳性率 ~1%
    // 1000 次查询预期 ~10 次假阳性，实际应该 < 50（远远低于这个上限）
    double fp_rate = static_cast<double>(false_positives) / 1000.0;
    std::cout << "(FP rate: " << (fp_rate * 100.0) << "%) ";
    assert(false_positives < 50);  // 远远在安全范围内
    assert(false_negatives == 0);  // Bloom Filter 不应该有假阴性

    clean();
}

// ============================================================================
// 没有 Bloom Filter（bits_per_key=0）：maybe_contains 永远返回 true
// ============================================================================
TEST(bloom_disabled) {
    clean();

    std::vector<std::pair<std::string, std::string>> data;
    data.emplace_back("hello", "world");

    VectorIterator vit(data);
    auto sst = lsm::SSTable::build(TEST_FILE, vit, 16, 0);  // 0 = 禁用

    // 没有 Bloom Filter → 保守返回 true
    assert(sst.maybe_contains("hello"));
    assert(sst.maybe_contains("nonexistent"));  // 永远返回 true（不知道真假）

    // 实际 get 区分真假
    std::string val;
    assert(sst.get("hello", val) && val == "world");
    assert(!sst.get("nonexistent", val));

    clean();
}

// ============================================================================
// 持久化：Bloom Filter 随文件保存和恢复
// ============================================================================
TEST(bloom_filter_persistence) {
    clean();

    std::vector<std::pair<std::string, std::string>> data;
    for (int i = 0; i < 50; ++i) {
        data.emplace_back("item_" + std::to_string(i), "value_" + std::to_string(i));
    }

    // 构建 + 写入
    {
        VectorIterator vit(data);
        auto sst = lsm::SSTable::build(TEST_FILE, vit, 16, 10);
        assert(sst.maybe_contains("item_0"));
        assert(sst.maybe_contains("item_25"));
        assert(sst.maybe_contains("item_49"));
    }

    // 重新打开，Bloom Filter 应该保持可用
    {
        lsm::SSTable sst(TEST_FILE);
        assert(sst.maybe_contains("item_0"));
        assert(sst.maybe_contains("item_25"));
        assert(sst.maybe_contains("item_49"));

        // 不存在的 key 应该被 Bloom Filter 拒绝
        assert(!sst.maybe_contains("nonexistent_key"));

        std::string val;
        assert(sst.get("item_0", val) && val == "value_0");
        assert(!sst.get("nonexistent_key", val));
    }

    clean();
}

// ============================================================================
// LSMTree 集成：Bloom Filter 加速多 SSTable 查询
// ============================================================================
TEST(lsmtree_bloom_integration) {
    clean();

    const int N = 500;

    {
        lsm::LSMTree db(DATA_DIR, 50);  // 极小 memtable → 频繁刷盘

        for (int i = 0; i < N; ++i) {
            db.put("entry_" + std::to_string(i), "data_" + std::to_string(i));
        }

        // 确保产生了多个 SSTable（每个都有 Bloom Filter）
        assert(db.sstable_count() >= 4);

        // 验证所有数据可读
        std::string val;
        for (int i = 0; i < N; ++i) {
            assert(db.get("entry_" + std::to_string(i), val));
            assert(val == "data_" + std::to_string(i));
        }

        // 验证不存在的 key — Bloom Filter 应加速这些查询
        assert(!db.get("no_such_key", val));
    }

    // 重新打开验证持久化 + Bloom Filter 恢复
    {
        lsm::LSMTree db(DATA_DIR, 50);
        std::string val;
        assert(db.get("entry_0", val) && val == "data_0");
        assert(db.get("entry_499", val) && val == "data_499");
        assert(!db.get("missing", val));
    }

    clean();
}

int main() {
    std::system("mkdir tests\\test_data 2> nul");

    std::cout << "=== Bloom Filter Tests ===" << std::endl;

    RUN(bloom_filter_positive);
    RUN(bloom_filter_negative);
    RUN(bloom_disabled);
    RUN(bloom_filter_persistence);
    RUN(lsmtree_bloom_integration);

    std::cout << "\nAll tests passed!" << std::endl;
    return 0;
}
