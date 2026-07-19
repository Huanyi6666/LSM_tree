// LSM-Tree C API 实现 — C++ 类 ↔ C 函数的桥梁
#include "lsm_api.h"
#include "lsm_tree.h"

#include <cstring>
#include <stdexcept>

// ============================================================================
// lsm_db_t — 对 LSMTree 的简单封装
//
// 【知识点：不透明指针】
// Python/c 代码只看到 "lsm_db_t*"（一个不完整的类型），不知道里面是什么。
// 实际的 C++ 对象藏在 .cpp 中。这实现了完美的信息隐藏。
// ============================================================================
struct lsm_db_t {
    lsm::LSMTree tree;

    lsm_db_t(const char* data_dir, size_t limit)
        : tree(data_dir, limit) {}
};

// ============================================================================
// 生命周期
// ============================================================================
extern "C" {

LSM_API lsm_db_t* lsm_open(const char* data_dir, size_t memtable_limit) {
    try {
        return new lsm_db_t(data_dir, memtable_limit);
    } catch (...) {
        return nullptr;
    }
}

LSM_API void lsm_close(lsm_db_t* db) {
    if (db) {
        delete db;
    }
}

// ============================================================================
// 读写
// ============================================================================
LSM_API int lsm_put(lsm_db_t* db, const char* key, const char* value) {
    if (!db || !key || !value) return LSM_ERROR;
    try {
        db->tree.put(key, value);
        return LSM_OK;
    } catch (...) {
        return LSM_ERROR;
    }
}

LSM_API int lsm_get(lsm_db_t* db,
                    const char* key,
                    char* buffer,
                    size_t buffer_size) {
    if (!db || !key || !buffer || buffer_size == 0) return LSM_ERROR;

    try {
        std::string value;
        if (db->tree.get(key, value)) {
            // 确保不越界 — 复制并保证 null-terminated
            size_t copy_len = (value.size() < buffer_size - 1)
                              ? value.size()
                              : buffer_size - 1;
            std::memcpy(buffer, value.data(), copy_len);
            buffer[copy_len] = '\0';
            return LSM_OK;
        }
        return LSM_NOTFOUND;
    } catch (...) {
        return LSM_ERROR;
    }
}

LSM_API int lsm_remove(lsm_db_t* db, const char* key) {
    if (!db || !key) return LSM_ERROR;
    try {
        db->tree.remove(key);
        return LSM_OK;
    } catch (...) {
        return LSM_ERROR;
    }
}

LSM_API void lsm_flush(lsm_db_t* db) {
    if (db) {
        try {
            db->tree.flush();
        } catch (...) {
            // 静默处理（C API 不抛异常）
        }
    }
}

} // extern "C"
