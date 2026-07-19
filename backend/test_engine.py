"""
test_engine.py — 验证 Python ctypes 能否调通 C++ LSM 引擎

【运行方式】
    cd backend
    python test_engine.py

【你会学到什么】
1. ctypes.CDLL — Python 如何加载 .dll/.so
2. ctypes 类型映射 — C 类型到 Python 类型的转换
3. argtypes/restype — 显式声明函数签名（否则 ctypes 默认假设返回 int）
4. create_string_buffer — Python 如何分配 C 兼容的缓冲区
"""

import ctypes
import os
import sys

# ---- 加载 DLL ----
# DLL 在 engine/ 目录下
dll_path = os.path.join(os.path.dirname(__file__), "..", "engine", "lsm_engine.dll")
dll_path = os.path.abspath(dll_path)

if not os.path.exists(dll_path):
    print(f"ERROR: DLL not found at {dll_path}")
    print("Run build_dll.sh first!")
    sys.exit(1)

engine = ctypes.CDLL(dll_path)

# ---- 声明 C 函数的参数和返回类型 ----
# 【知识点】如果不设置 argtypes/restype，ctypes 默认假设所有参数是 int，
# 返回 int。对于指针参数，必须显式声明。

# lsm_open(const char* data_dir, size_t memtable_limit) -> lsm_db_t*
engine.lsm_open.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
engine.lsm_open.restype = ctypes.c_void_p   # 返回不透明指针

# lsm_close(lsm_db_t* db)
engine.lsm_close.argtypes = [ctypes.c_void_p]
engine.lsm_close.restype = None

# lsm_put(lsm_db_t* db, const char* key, const char* value) -> int
engine.lsm_put.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
engine.lsm_put.restype = ctypes.c_int

# lsm_get(lsm_db_t* db, const char* key, char* buffer, size_t buffer_size) -> int
engine.lsm_get.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                           ctypes.c_char_p, ctypes.c_size_t]
engine.lsm_get.restype = ctypes.c_int

# lsm_remove(lsm_db_t* db, const char* key) -> int
engine.lsm_remove.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
engine.lsm_remove.restype = ctypes.c_int

# lsm_flush(lsm_db_t* db)
engine.lsm_flush.argtypes = [ctypes.c_void_p]
engine.lsm_flush.restype = None

# ---- 测试 ----
LSM_OK = 0
LSM_NOTFOUND = -1

def test():
    print("=== Python ctypes <-> C++ Engine Test ===")

    # 1. 打开数据库
    data_dir = os.path.join(os.path.dirname(__file__), "test_lsm_data")
    os.makedirs(data_dir, exist_ok=True)

    db = engine.lsm_open(data_dir.encode("utf-8"), 4 * 1024 * 1024)  # 4MB
    assert db is not None, "Failed to open database"
    print("1. Database opened")

    # 2. 写入数据
    engine.lsm_put(db, b"hello", b"world")
    engine.lsm_put(db, b"count", b"42")
    engine.lsm_put(db, b"name", b"LSM-Tree")
    print("2. Data inserted")

    # 3. 查询数据
    buf = ctypes.create_string_buffer(256)
    rc = engine.lsm_get(db, b"hello", buf, 256)
    assert rc == LSM_OK, f"Expected OK, got {rc}"
    assert buf.value.decode("utf-8") == "world"
    print(f"3. Get 'hello' -> '{buf.value.decode()}'")

    rc = engine.lsm_get(db, b"count", buf, 256)
    assert rc == LSM_OK
    print(f"   Get 'count' -> '{buf.value.decode()}'")

    # 4. 查询不存在的 key
    rc = engine.lsm_get(db, b"nope", buf, 256)
    assert rc == LSM_NOTFOUND
    print("4. Get 'nope' -> NOT FOUND (correct)")

    # 5. 删除
    engine.lsm_put(db, b"temp", b"delete_me")
    engine.lsm_remove(db, b"temp")
    rc = engine.lsm_get(db, b"temp", buf, 256)
    assert rc == LSM_NOTFOUND
    print("5. Delete works (tombstone recorded)")

    # 6. 刷盘 + 关闭
    engine.lsm_flush(db)
    engine.lsm_close(db)
    print("6. Database flushed and closed")

    # 7. 重新打开，验证持久化
    db2 = engine.lsm_open(data_dir.encode("utf-8"), 4 * 1024 * 1024)
    buf2 = ctypes.create_string_buffer(256)
    rc = engine.lsm_get(db2, b"hello", buf2, 256)
    assert rc == LSM_OK and buf2.value.decode() == "world"
    print(f"7. Reopen -> 'hello' still = '{buf2.value.decode()}' (persisted!)")

    engine.lsm_close(db2)

    # 清理
    import shutil
    shutil.rmtree(data_dir, ignore_errors=True)

    print("\n*** All Python <-> C++ bridge tests passed! ***")

if __name__ == "__main__":
    test()
