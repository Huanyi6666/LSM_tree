// Block Cache 单元测试 + LSMTree 集成测试
#include "block_cache.h"
#include "lsm_tree.h"
#include "memtable.h"
#include "sstable.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#define TEST(name) void test_##name()
#define RUN(name) do { \
    std::cout << "  Running " #name "... "; \
    test_##name(); \
    std::cout << "PASSED" << std::endl; \
} while(0)

const std::string TEST_FILE = "tests/test_data/test_block_cache.sst";
const std::string DB_DIR = "tests/test_data/block_cache_db";

void clean_files() {
    std::remove(TEST_FILE.c_str());
#ifdef _WIN32
    std::system("rmdir /s /q tests\\test_data\\block_cache_db 2> nul");
#else
    std::system("rm -rf tests/test_data/block_cache_db 2> /dev/null");
#endif
}

class MemTableAdapter : public lsm::SSTable::MemTableIterator {
public:
    explicit MemTableAdapter(const lsm::MemTable& mt) : it_(mt.begin()) {}

    bool valid() const override { return it_.valid(); }
    void next() override { it_.next(); }
    std::string key() const override { return it_.key(); }
    std::string value() const override { return it_.value(); }

private:
    lsm::MemTable::Iterator it_;
};

static lsm::SSTable make_table(int count) {
    lsm::MemTable mt;
    for (int i = 0; i < count; ++i) {
        mt.put("key_" + std::to_string(i), "value_" + std::to_string(i));
    }
    MemTableAdapter adapter(mt);
    // 64B 的块很小，保证测试数据跨多个块，才能观察命中与淘汰。
    return lsm::SSTable::build(TEST_FILE, adapter, 64, 10);
}

static void flip_byte(const std::string& path, std::streamoff pos) {
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    assert(file.is_open());
    file.seekg(pos);
    char c = 0;
    file.read(&c, 1);
    assert(file.good());
    c ^= static_cast<char>(0xFF);
    file.seekp(pos);
    file.write(&c, 1);
    assert(file.good());
}

TEST(cache_hit_and_miss) {
    clean_files();
    lsm::BlockCache cache(1024 * 1024);
    lsm::SSTable table = make_table(100);
    table.set_cache(&cache);

    std::string value;
    assert(table.get("key_0", value) && value == "value_0");
    auto first = cache.stats();
    assert(first.misses >= 1);

    assert(table.get("key_0", value) && value == "value_0");
    auto second = cache.stats();
    assert(second.hits >= 1);
}

TEST(cache_eviction) {
    clean_files();
    // 容量刻意很小，迫使 Clock 在多次跨块查询时淘汰旧块。
    lsm::BlockCache cache(512);
    lsm::SSTable table = make_table(100);
    table.set_cache(&cache);

    std::string value;
    for (int i = 0; i < 60; ++i) {
        const std::string key = "key_" + std::to_string(i);
        assert(table.get(key, value));
        assert(value == "value_" + std::to_string(i));
    }

    auto stats = cache.stats();
    assert(stats.evictions > 0);
    assert(stats.resident_bytes <= stats.capacity_bytes);
}

TEST(cache_disabled) {
    clean_files();
    lsm::BlockCache cache(0);
    lsm::SSTable table = make_table(20);
    table.set_cache(&cache);

    std::string value;
    assert(table.get("key_0", value) && value == "value_0");
    assert(table.get("key_0", value) && value == "value_0");

    auto stats = cache.stats();
    assert(stats.hits == 0);
    assert(stats.misses == 0);
    assert(stats.bypasses >= 2);
}

TEST(cache_invalidate_file) {
    clean_files();
    lsm::BlockCache cache(1024 * 1024);
    lsm::SSTable table = make_table(20);
    table.set_cache(&cache);

    std::string value;
    assert(table.get("key_0", value));
    assert(cache.stats().resident_bytes > 0);

    cache.invalidate_file(TEST_FILE);
    assert(cache.stats().resident_bytes == 0);
    assert(cache.stats().invalidations > 0);

    // 失效后仍可重新从文件读入，结果必须正确。
    assert(table.get("key_0", value) && value == "value_0");
}

TEST(cache_invalidate_files_batch) {
    clean_files();
    lsm::BlockCache cache(1024 * 1024);
    lsm::SSTable table = make_table(100);
    table.set_cache(&cache);

    std::string value;
    assert(table.get("key_0", value));
    assert(table.get("key_50", value));
    assert(cache.stats().resident_bytes > 0);

    std::vector<std::string> old_paths = {TEST_FILE, "not-a-real-sstable"};
    cache.invalidate_files(old_paths);
    assert(cache.stats().resident_bytes == 0);
    assert(cache.stats().invalidations > 0);

    // 批量失效后重新读，缓存仍能正常工作。
    assert(table.get("key_50", value) && value == "value_50");
    assert(cache.stats().hits == 0);
}

TEST(cache_refill_checks_crc) {
    clean_files();
    lsm::BlockCache cache(1024 * 1024);
    lsm::SSTable table = make_table(20);
    table.set_cache(&cache);

    std::string value;
    assert(table.get("key_0", value));
    cache.clear();

    // 40B 文件头之后是第一块的块头/entries；翻转第一条 entry 的 key 字节。
    flip_byte(TEST_FILE, 72);
    bool threw = false;
    try {
        table.get("key_0", value);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    assert(threw);
}

TEST(lsmtree_cache_integration) {
    clean_files();
    {
        // 小 MemTable 让写路径产生多个 SSTable，再验证 compact 后缓存仍正确。
        lsm::LSMTree db(DB_DIR, 2000, 1024 * 1024);
        for (int i = 0; i < 200; ++i) {
            db.put("key_" + std::to_string(i), "value_" + std::to_string(i));
        }
        db.flush();

        std::string value;
        assert(db.get("key_0", value) && value == "value_0");
        assert(db.get("key_0", value) && value == "value_0");
        assert(db.block_cache_stats().hits >= 1);

        db.compact();
        assert(db.get("key_0", value) && value == "value_0");
        assert(db.get("key_199", value) && value == "value_199");
    }
    clean_files();
}

int main() {
    std::system("mkdir tests\\test_data 2> nul");

    std::cout << "=== Block Cache Tests ===" << std::endl;
    RUN(cache_hit_and_miss);
    RUN(cache_eviction);
    RUN(cache_disabled);
    RUN(cache_invalidate_file);
    RUN(cache_invalidate_files_batch);
    RUN(cache_refill_checks_crc);
    RUN(lsmtree_cache_integration);

    std::cout << "\nAll tests passed!" << std::endl;
    return 0;
}
