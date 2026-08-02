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
    //这个结构体包含一个树，其构造方法是指定树的存储路径和大小限制
    lsm_db_t(const char* data_dir, size_t limit)
        : tree(data_dir, limit) {}
};

// ============================================================================
// 生命周期
// ============================================================================
//接口，用于调用api
extern "C" {
//创建或打开数据库
LSM_API lsm_db_t* lsm_open(const char* data_dir, size_t memtable_limit) {
    try {
        //尝试返回lsm_tree
        return new lsm_db_t(data_dir, memtable_limit);
    } catch (...) {
        return nullptr;
    }
}

LSM_API void lsm_close(lsm_db_t* db) {
    if (db) {
        //释放树
        delete db;
    }
}

// ============================================================================
// 读写
// ============================================================================
LSM_API int lsm_put(lsm_db_t* db, const char* key, const char* value) {
    //确认输入合规(db和kv全在)
    if (!db || !key || !value) return LSM_ERROR;
    try {
        //调用tree的put函数来放入数据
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
    //这里传参有buffer和buffersize是给返回值提供存储地址
    try {
        std::string value;
        if (db->tree.get(key, value)) {
            // 复制操作，会把value中定长的数据复制到buffer中
            //末尾固定为\0终止符，这里的缺陷是若value比buffer大返回value不全面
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
//调用remove
LSM_API int lsm_remove(lsm_db_t* db, const char* key) {
    if (!db || !key) return LSM_ERROR;
    try {
        db->tree.remove(key);
        return LSM_OK;
    } catch (...) {
        return LSM_ERROR;
    }
}
//调用flush刷盘
LSM_API void lsm_flush(lsm_db_t* db) {
    if (db) {
        try {
            db->tree.flush();
        } catch (...) {
            // 静默处理（C API 不抛异常）
        }
    }
}

// ============================================================================
// 范围查询 — 扫描迭代器
// ============================================================================
struct lsm_scan_t {
    lsm::LSMTree::Iterator iter;
    bool exhausted;

    lsm_scan_t(lsm::LSMTree::Iterator it)
        : iter(std::move(it)), exhausted(false) {}
};

LSM_API lsm_scan_t* lsm_scan_begin(lsm_db_t* db, const char* start_key) {
    if (!db) return nullptr;
    try {
        std::string start = start_key ? start_key : "";
        auto it = db->tree.scan(start);
        auto* scan = new lsm_scan_t(std::move(it));
        if (!scan->iter.valid()) {
            scan->exhausted = true;
        }
        return scan;
    } catch (...) {
        return nullptr;
    }
}

LSM_API int lsm_scan_next(lsm_scan_t* scan,
                          char* key_buf, size_t key_buf_size,
                          char* val_buf, size_t val_buf_size) {
    if (!scan || !key_buf || !val_buf
        || key_buf_size == 0 || val_buf_size == 0) {
        return LSM_ERROR;
    }
    if (scan->exhausted) {
        return LSM_NOTFOUND;
    }

    try {
        // 复制当前条目的 key 和 value
        const std::string& k = scan->iter.key();
        const std::string& v = scan->iter.value();

        size_t k_copy = (k.size() < key_buf_size - 1) ? k.size() : key_buf_size - 1;
        size_t v_copy = (v.size() < val_buf_size - 1) ? v.size() : val_buf_size - 1;

        std::memcpy(key_buf, k.data(), k_copy);
        key_buf[k_copy] = '\0';
        std::memcpy(val_buf, v.data(), v_copy);
        val_buf[v_copy] = '\0';

        // 推进到下一条
        scan->iter.next();
        if (!scan->iter.valid()) {
            scan->exhausted = true;
        }

        return LSM_OK;
    } catch (...) {
        return LSM_ERROR;
    }
}

LSM_API void lsm_scan_end(lsm_scan_t* scan) {
    delete scan;
}

} // extern "C"
