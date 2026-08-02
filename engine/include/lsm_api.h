#pragma once

// ============================================================================
// LSM-Tree C API — 供 Python ctypes 调用的纯 C 接口
//
// 【为什么需要 C API？】
// Python 不能直接调用 C++ 类（因为 C++ 的 name mangling 会搞乱函数名）。
// 我们需要一个"桥梁" — 用 extern "C" 导出的纯 C 函数，参数用基础类型。
// Python 的 ctypes 模块可以加载 .dll/.so 并调用这些 C 函数。
//
// 【设计要点】
// 1. 不透明指针 (opaque pointer)：Python 侧只持有 void* 句柄，不关心内部结构
// 2. 返回值用 int 表示状态：0=成功, -1=未找到, 其他负数=错误
// 3. get 操作用 caller-provided buffer 返回结果（C 经典模式）
// ============================================================================

#include <stddef.h>  // size_t

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _WIN32
    #ifdef LSM_EXPORT
        #define LSM_API __declspec(dllexport)
    #else
        #define LSM_API __declspec(dllimport)
    #endif
#else
    #define LSM_API __attribute__((visibility("default")))
#endif

// 不透明句柄 — Python 侧只会看到这个指针
typedef struct lsm_db_t lsm_db_t;

// 返回值状态码
#define LSM_OK        0
#define LSM_NOTFOUND -1
#define LSM_ERROR    -2

// ---- 生命周期 ----

// 打开（或创建）数据库。返回句柄，失败返回 NULL
LSM_API lsm_db_t* lsm_open(const char* data_dir, size_t memtable_limit);

// 关闭数据库（将内存中数据刷盘并释放资源）
LSM_API void lsm_close(lsm_db_t* db);

// ---- 读写操作 ----

// 写入键值对。返回 LSM_OK
LSM_API int lsm_put(lsm_db_t* db, const char* key, const char* value);

// 查询 key 对应的 value。
// buffer: 调用者提供的缓冲区
// buffer_size: 缓冲区大小（字节）
// 返回: LSM_OK 成功（value 已写入 buffer）
//       LSM_NOTFOUND key 不存在或已被删除
LSM_API int lsm_get(lsm_db_t* db,
                    const char* key,
                    char* buffer,
                    size_t buffer_size);

// 删除 key（写入墓碑）
LSM_API int lsm_remove(lsm_db_t* db, const char* key);

// 强制刷盘
LSM_API void lsm_flush(lsm_db_t* db);

// ---- 范围查询 ----

// 不透明句柄 — 范围扫描迭代器
typedef struct lsm_scan_t lsm_scan_t;

// 创建范围扫描迭代器，定位到第一个 ≥ start_key 的条目
// start_key 为空字符串则从头开始
LSM_API lsm_scan_t* lsm_scan_begin(lsm_db_t* db, const char* start_key);

// 获取当前条目并推进到下一个
// key_buf / val_buf: 调用者提供的缓冲区
// 返回: LSM_OK 成功（key/value 已写入缓冲区）
//       LSM_NOTFOUND 遍历结束（无更多条目）
LSM_API int lsm_scan_next(lsm_scan_t* iter,
                          char* key_buf, size_t key_buf_size,
                          char* val_buf, size_t val_buf_size);

// 释放扫描迭代器
LSM_API void lsm_scan_end(lsm_scan_t* iter);

#ifdef __cplusplus
}
#endif
