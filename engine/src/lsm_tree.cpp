//读代码顺序skiplist.h → memtable → sstable → wal → lsm_tree。
// LSMTree 实现 — LSM-Tree 引擎的总控制器
#include "lsm_tree.h"
#include "block_cache.h"
#include "memtable.h"
#include "sstable.h"
#include "wal.h"

#include <algorithm>   // sort
#include <cerrno>      // errno（删除旧 SSTable 失败时报错用）
#include <cstdio>      // sprintf, sscanf
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>    // _mkdir (Windows)
#include <windows.h>   // FindFirstFile, FindNextFile
#else
#include <dirent.h>    // opendir, readdir
#include <sys/stat.h>  // mkdir (POSIX)
#endif

namespace lsm {

// ============================================================================
// MemTable → SSTable::MemTableIterator 适配器
// ============================================================================
class MemTableFlushAdapter : public SSTable::MemTableIterator {
public:
    explicit MemTableFlushAdapter(const MemTable& mt) : it_(mt.begin()) {}

    bool valid() const override        { return it_.valid(); }
    void next() override               { it_.next(); }
    std::string key() const override   { return it_.key(); }
    std::string value() const override { return it_.value(); }

private:
    // 注意：这里只持有迭代器的拷贝，不持有 MemTable 的引用。
    // 调用者需要保证 MemTable 在迭代期间存活。
    MemTable::Iterator it_;
};

// ============================================================================
// RangeScan 合并迭代器 — 合并 MemTable + 多个 SSTable 的 K+1 路归并
//
// 【归并逻辑】
// source 0 = MemTable（最新数据）
// source 1..N = SSTable（从新到旧）
// 每轮找出全局最小 key，取最新版本（source 索引最小 = 最新），
// 跳过墓碑，推进所有拥有此 key 的 source。
// ============================================================================
struct LSMTree::Iterator::Impl {
    MemTable::Iterator mem_iter;
    std::vector<SSTable::Iterator> sst_iters;
    std::string current_key;
    std::string current_value;
    bool valid_flag;

    Impl(const MemTable& mem, const std::vector<std::unique_ptr<SSTable>>& ssts,
         const std::string& start_key)
        : valid_flag(false)
    {
        // 创建 MemTable 迭代器并 seek
        mem_iter = mem.begin();
        if (!start_key.empty()) {
            mem_iter.seek(start_key);
        }

        // 为每个 SSTable 创建迭代器并 seek
        for (const auto& sst : ssts) {
            auto it = sst->begin();
            if (!start_key.empty()) {
                it.seek(start_key);
            }
            sst_iters.push_back(std::move(it));
        }

        // 预读第一条有效条目
        advance();
    }

    void advance() {
        while (true) {
            // 第一步：在所有有效 source 中找 key 最小的
            // source 0 = MemTable, source 1..N = SSTables
            int min_src = -1;
            std::string min_key;
            
            // 检查 MemTable（source 0）
            if (mem_iter.valid()) {
                min_src = 0;
                min_key = mem_iter.key();
            }

            // 检查各个 SSTable（source 1..N）
            for (size_t i = 0; i < sst_iters.size(); ++i) {
                if (sst_iters[i].valid()) {
                    if (min_src == -1 || sst_iters[i].key() < min_key) {
                        min_src = static_cast<int>(i) + 1;  // source = i+1
                        min_key = sst_iters[i].key();
                    }
                }
            }

            // 没有有效 source → 遍历结束
            if (min_src == -1) {
                valid_flag = false;
                return;
            }

            // 第二步：检查有没有更新的 source（索引更小）也包含同一个 key
            // 但是鉴于前文循环中保证了sst_iters.key<min_key，这里实际上存在防御性冗余
            // 这里的if判断和下文的for循环都可以删除而不影响实际功能
            int newest_src = min_src;
            if (min_src > 0 && mem_iter.valid() && mem_iter.key() == min_key) {
                newest_src = 0;
            }
            // 仅在 min_src > 1 时检查前面的 SSTable
            for (int i = 0; min_src > 0 && i < min_src - 1; ++i) {
                if (sst_iters[i].valid() && sst_iters[i].key() == min_key) {
                    newest_src = i + 1;
                    break;
                }
            }

            // 第三步：读取最新版本的值
            std::string val;
            if (newest_src == 0) {
                val = mem_iter.value();
            } else {
                val = sst_iters[newest_src - 1].value();
            }

            // 第四步：推进所有拥有这个 key 的 source
            if (mem_iter.valid() && mem_iter.key() == min_key) {
                mem_iter.next();
            }
            for (auto& it : sst_iters) {
                if (it.valid() && it.key() == min_key) {
                    it.next();
                }
            }

            // 第五步：跳过墓碑
            if (val == TOMBSTONE) {
                continue;
            }

            current_key   = min_key;
            current_value = val;
            valid_flag = true;
            return;
        }
    }
};

// ============================================================================
// Compaction 合并迭代器 — K 路归并多个 SSTable 的有序条目
//
// 【归并逻辑】
// 每个 SSTable 内部的 entry 已按 key 排序。合并迭代器维护 N 个
// SSTable::Iterator，每轮找出全局最小的 key，取最新版本（索引最小
// = 最新的 SSTable），跳过旧版本和墓碑。
// ============================================================================
class MergeIterator : public SSTable::MemTableIterator {
public:
    explicit MergeIterator(std::vector<SSTable::Iterator> iterators)
        : iters_(std::move(iterators)), valid_(false)
    {
        advance();
    }

    bool valid() const override { return valid_; }
    void next() override { advance(); }
    std::string key() const override { return current_key_; }
    std::string value() const override { return current_value_; }

private:
    void advance() {
        while (true) {
            // 第一步：在所有有效迭代器中找 key 最小的
            int min_idx = -1;
            std::string min_key;
            //这里会迭代一轮，旨在找到第x个最小KV进行排序
            //这里的i指代当前迭代器，size是迭代器/sstable数
            for (size_t i = 0; i < iters_.size(); ++i) {
                //若当前迭代器有效
                if (iters_[i].valid()) {
                    //则比较最小迭代器并复制
                    if (min_idx == -1 || iters_[i].key() < min_key) {
                        //显示转换
                        min_idx = static_cast<int>(i);
                        min_key = iters_[i].key();
                    }
                }
            }

            // 没有有效迭代器了 → 归并结束
            if (min_idx == -1) {
                valid_ = false;
                return;
            }

            // 第二步：检查有没有更新（索引更小）的 SSTable 也包含这个 key
            // 同样的防御性冗余
            int newest_idx = min_idx;
            for (int i = 0; i < min_idx; ++i) {
                if (iters_[i].valid() && iters_[i].key() == min_key) {
                    newest_idx = i;
                    break;  // 找到了更新的版本
                }
            }

            // 第三步：保存最新版本的值（在推进前）
            std::string val = iters_[newest_idx].value();

            // 第四步：推进所有拥有这个 key 的迭代器
            for (auto& it : iters_) {
                if (it.valid() && it.key() == min_key) {
                    it.next();
                }
            }

            // 第五步：跳过墓碑（全量 Compaction 可以安全丢弃墓碑）
            // 因为所有层级的 SSTable 都参与合并，没有更老的数据需要遮盖
            if (val == TOMBSTONE) {
                continue;  // 回到 while 循环，找下一个 key
            }

            current_key_   = min_key;
            current_value_ = val;
            valid_ = true;
            return;
        }
    }

    std::vector<SSTable::Iterator> iters_;
    std::string current_key_;
    std::string current_value_;
    bool valid_;
};

// ============================================================================
// 工具：扫描目录中已有的 SSTable 文件
// ============================================================================
static std::vector<std::string> find_sstable_files(const std::string& dir) {
    std::vector<std::string> result;//提前声明result

#ifdef _WIN32
    // Windows: 用 FindFirstFile / FindNextFile
    std::string pattern = dir + "\\sstable_*.lsm";//构造搜索字符串，"路径"\\sstabel_*.lsm
    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);//使用pattern作为参数查找文件传入fd
    if (hFind == INVALID_HANDLE_VALUE) {
        return result;  // 若没有匹配的文件则返回空字符串
    }
    //若有则把当前filename推入result
    //并且重复找下一个匹配文件，最后关闭查找
    do {
        result.push_back(fd.cFileName);
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
    //最后会得到result为一个包含所有sstable_*.lsm文件名的vector
#else
    // 获取目录流
    DIR* dp = opendir(dir.c_str());
    //若目录不存在则直接返回空result
    if (!dp) return result;
    struct dirent* entry;
    while ((entry = readdir(dp)) != nullptr) {
        std::string name = entry->d_name;
        // 简单匹配: 以 sstable_ 开头，以 .lsm 结尾
        if (name.find("sstable_") == 0 &&
            name.find(".lsm") == name.size() - 4) {
            result.push_back(name);
        }
    }
    closedir(dp);
#endif
    return result;
}

// ============================================================================
// 构造 / 析构
// ============================================================================
LSMTree::LSMTree(const std::string& data_dir, size_t memtable_limit,
                 size_t block_cache_limit)
    : data_dir_(data_dir)
    , memtable_limit_(memtable_limit)
    , memtable_(std::make_unique<MemTable>(memtable_limit))
    , block_cache_(std::make_unique<BlockCache>(block_cache_limit))
    , sstable_seq_(0)
{
    // 确保数据目录存在
    #ifdef _WIN32
        _mkdir(data_dir_.c_str());
    #else
        mkdir(data_dir_.c_str(), 0755);
    #endif

    // 扫描已有 SSTable 文件，按序号加载
    auto files = find_sstable_files(data_dir_);
    // 按文件名排序（等同于按序号排序，因为 sstable_000001 的字典序=数字序）
    std::sort(files.begin(), files.end());

    int max_seq = -1;
    for (const auto& fname : files) {
        std::string full_path = data_dir_ + "/" + fname;
        try {
            auto sst = std::make_unique<SSTable>(full_path);//读取每个sstable并且实例化放入sstables
            sst->set_cache(block_cache_.get());//相应的读取
            sstables_.push_back(std::move(sst));
        } catch (const std::exception& e) {
            std::cerr << "[LSMTree] Warning: cannot open " << full_path
                      << ": " << e.what() << std::endl;
        }

        // 从文件名中提取序号
        int seq = 0;
        std::sscanf(fname.c_str(), "sstable_%d.lsm", &seq);
        if (seq > max_seq) max_seq = seq;
    }
    sstable_seq_ = max_seq + 1;  // 接着最大序号后面编号

    // 新加载的 SSTable 保存在 sstables_ 中
    // 注意：find_sstable_files 返回的是按文件名排序（等同于按序号），
    // 所以越新的文件越靠后。但我们的 get 是从前向后查（0 = 最新），
    // 所以需要反转。
    std::reverse(sstables_.begin(), sstables_.end());

    // ---- WAL 崩溃恢复 ----
    // WAL 文件路径：data_dir/wal.log
    // 每次 flush 后会 close_and_clear()（删除 WAL 文件）
    // 所以如果 WAL 文件存在 = 上次没有正常 flush = 需要恢复
    wal_ = std::make_unique<WAL>();
    std::string wal_path = data_dir_ + "/wal.log";
    //这里的recover只是一个返回值，但实际上已经进行了重放操作并且把重放次数记录下来了
    int recovered = WAL::replay(wal_path, [this](const std::string& key, const std::string& value) {
        // 将 WAL 中的每条记录重放到 MemTable
        // 注意：墓碑值（TOMBSTONE）也会被重放，恢复删除状态
        memtable_->put(key, value);
    });

    if (recovered > 0) {
        std::cout << "[LSMTree] WAL recovery: replayed " << recovered
                  << " records into MemTable" << std::endl;

        // 恢复后如果 MemTable 满了，立刻刷盘
        if (memtable_->is_full()) {
            flush_memtable();
        }
    } else if (recovered == -1) {
        // WAL 文件不存在 → 正常情况（上次关闭时已 flush）
    }

    // 打开 WAL 准备接收新的写入
    // 注意：即使 WAL 文件刚被 replay 过，open() 也会追加写入
    // 这在 flush 之前没问题，因为 flush 会 close_and_clear()
    wal_->open(wal_path);
}

LSMTree::~LSMTree() {
    // 关闭前把 MemTable 中剩余数据刷盘
    try {
        flush();
    } catch (const std::exception& e) {
        // 析构函数中不抛出异常（会导致 std::terminate）
        std::cerr << "[LSMTree] flush on destroy failed: " << e.what() << std::endl;
    }
}

// ============================================================================
// 文件名生成
// ============================================================================
std::string LSMTree::next_sstable_path() const {
    // 文件名格式：data_dir/sstable_000001.lsm
    // sstable_seq_ 自增，保证不重名
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s/sstable_%06d.lsm",
                  data_dir_.c_str(), sstable_seq_);
    return std::string(buf);
}

// ============================================================================
// 内部：刷盘
// ============================================================================
void LSMTree::flush_memtable() {
    // 若没有任何数据则不做操作直接返回
    if (memtable_->size() == 0) {
        return;
    }

    // 1. 把旧 MemTable 移出来，换上新的空 MemTable
    //    这样后续的写入可以立刻进入新 MemTable，不阻塞
    auto old_memtable = std::move(memtable_);
    memtable_ = std::make_unique<MemTable>(memtable_limit_);

    // 2. 获取下一个memtable应该取的名字
    std::string path = next_sstable_path();
    ++sstable_seq_;
    //把旧的memtable放入适配器做成sstable
    MemTableFlushAdapter adapter(*old_memtable);
    auto sstable = std::make_unique<SSTable>(
        SSTable::build(path, adapter)
    );
    sstable->set_cache(block_cache_.get());

    // 3. 新 SSTable 插入列表最前面（最新）
    sstables_.insert(sstables_.begin(), std::move(sstable));

    // 4. WAL 使命完成 — 旧 MemTable 数据已安全写入并 fsync 进 SSTable
    //    注意：这里不需要再 wal_->sync() 了
    //    - 上一步 SSTable::build 内部已经 fsync 过，旧数据真正落盘
    //    - 而这个 WAL 文件马上就要被删掉，sync 一个即将删除的文件毫无意义
    //    正确且唯一的持久化顺序是：先 fsync SSTable → 再删 WAL
    wal_->close_and_clear();
    // 立即重新打开 WAL，为新的 MemTable 做准备
    //这里的操作是删除wal再重新创建，因为旧数据已经安全落入SSTable了
    std::string wal_path = data_dir_ + "/wal.log";
    wal_->open(wal_path);
}

// ============================================================================
// put
// ============================================================================
void LSMTree::put(const std::string& key, const std::string& value) {
    // 【WAL 的核心】先写日志，再写内存
    // 顺序不能反：如果先写 MemTable 再写 WAL，而写完 MemTable 后崩溃，
    // WAL 里没这条记录 → 重启后数据丢失
    wal_->append(key, value);
    memtable_->put(key, value);

    // 【为什么这里不 fsync？】
    // 如果每条 put 都等 fsync，等于每写一条就要等磁盘刷一次（毫秒级），
    // 写入吞吐会掉到极低。真实数据库用 group commit（攒一批一起 fsync）折中。
    // 本引擎的选择：
    //   - append 时已 fflush → 记录进了操作系统页缓存 → 进程崩溃不丢
    //   - 真正落盘由 flush 时 SSTable 的 fsync 承担 → 持久化粒度 = "一次 flush"
    // 想更严格的话，把 wal_->sync() 加到这里即可，代价是每次 put 都等磁盘。

    // 如果 MemTable 满了，触发刷盘
    if (memtable_->is_full()) {
        flush_memtable();
    }
}

// ============================================================================
// get — LSM-tree 的查找逻辑（LSM-tree 的核心算法之一）
//
// 【查找顺序】
// MemTable → SSTable[0] → SSTable[1] → ... → 找不到
//   ↑最新                     ↑较旧           ↑最旧
//
// 【为什么从新往旧查？】
// 因为同一个 key 可能在多个层级中出现（更新/删除产生了新版本）。
// 最新版本一定在最上层 → 一旦找到就立即返回（包括墓碑）。
// ============================================================================
bool LSMTree::get(const std::string& key, std::string& value) {
    // 第一步：查 MemTable（最新数据）
    // 用 get_raw() 而不是 get()，因为我们需要知道 key 是否被标记为墓碑。
    // 如果是墓碑 → 直接返回 false，不去 SSTable 中找旧值。
    std::string raw;
    if (memtable_->get_raw(key, raw)) {
        if (raw == TOMBSTONE) {
            return false;   // 最新版本是墓碑 → key 已删除
        }
        value = raw;
        return true;
    }

    // 第二步：从新到旧查 SSTable
    for (const auto& sst : sstables_) {
        // ★ Bloom Filter 快速过滤：跳过"确定不包含此 key"的 SSTable
        // 省去文件 I/O + 索引二分查找
        if (!sst->maybe_contains(key)) {
            continue;
        }

        std::string val;
        if (sst->get(key, val)) {
            if (val == TOMBSTONE) {
                return false;   // 墓碑 — key 已被删除
            }
            value = val;
            return true;
        }
    }

    return false;  // 所有层级都没找到
}

// ============================================================================
// remove
// ============================================================================
void LSMTree::remove(const std::string& key) {
    // 删除 = 写入墓碑
    // 直接调用 put(key, TOMBSTONE)，这样 WAL 中也会记录墓碑
    // → 崩溃恢复后删除状态不会丢失
    put(key, TOMBSTONE);
}

// ============================================================================
// 强制刷盘
// ============================================================================
void LSMTree::flush() {
    flush_memtable();
}

// ============================================================================
// Compaction — 合并所有 SSTable
//
// 【算法概述】
// 1. 先把 MemTable 刷盘（保证所有数据都在 SSTable 中）
// 2. 用 MergeIterator 做 K 路归并
// 3. 将归并结果写入新 SSTable
// 4. 删除旧 SSTable，替换为新 SSTable
//(目前没有做sstable分层，故compact会在flush后固定进行)
// 【为什么 Compaction 是必要的】
// 每次 flush 都产生一个新 SSTable。经过足够多次写入后，SSTable
// 数量变得很大，get() 需要遍历很多文件才能找到 key → 读放大。
// Compaction 把多个文件合并成一个 → 减少读放大。
//
// 【墓碑清理】
// 全量 Compaction 覆盖所有 SSTable，没有"更老的数据"需要屏蔽，
// 所以墓碑可以安全删除。
// ============================================================================
size_t LSMTree::compact() {
    // 0. 先把 MemTable 里的最新数据刷盘
    flush();

    // 1. 边界情况：没有或只有一个 SSTable 时，合并没有意义
    if (sstables_.size() <= 1) {
        return sstables_.size();
    }

    // 【为什么先把旧文件路径抄一份？】
    // 第 4 步会先析构旧的 SSTable 对象，析构之后就取不到 filepath() 了，
    // 所以要在动手之前把"待删除的旧文件"记下来。
    std::vector<std::string> old_paths;
    old_paths.reserve(sstables_.size());
    for (const auto& sst : sstables_) {
        old_paths.push_back(sst->filepath());
    }

    // 2~3. K 路归并 → 写入新 SSTable
    // 注意：sstables_ 是从新到旧排列的，MergeIterator 需要这个顺序
    std::string compact_path = next_sstable_path();
    ++sstable_seq_;

    // 用一对花括号把"归并阶段"圈起来：
    // 块结束时迭代器析构，它们各自持有的 ifstream 句柄随之关闭
    // （SSTable::Iterator::Impl 里是独立打开的一份句柄）。
    // 旧文件的读句柄必须先关掉，第 4 步才能删掉它们。
    std::unique_ptr<SSTable> compacted;//compact后的sstable
    bool merged_all_tombstones = false;
    {
        std::vector<SSTable::Iterator> iters;
        iters.reserve(sstables_.size());
        for (const auto& sst : sstables_) {
            //找到每个sstable中最小的键值
            iters.push_back(sst->begin());
        }
        //上述k路归并完后iters就是整个有效的记录串
        MergeIterator merge_iter(std::move(iters));

        // 如果归并后没有有效数据（全是墓碑），不创建空文件
        if (!merge_iter.valid()) {
            merged_all_tombstones = true;
        } else {
            // 构建合并后的 SSTable
            compacted = std::make_unique<SSTable>(
                SSTable::build(compact_path, merge_iter)
            );
            compacted->set_cache(block_cache_.get());
        }
    }

    // 4. 先释放旧的 SSTable 对象（析构会关闭它们自己的 file_ 句柄），
    //    再删除磁盘上的旧文件。
    //    【顺序不能颠倒】Windows 不允许删除仍被打开的文件：
    //    如果边持有句柄边删，std::remove 会失败并返回非 0（errno=EACCES，
    //    对应 ERROR_SHARING_VIOLATION）；旧代码忽略了返回值，
    //    于是旧文件全部残留在磁盘上，下次打开还会被当成有效 SSTable 加载。
    // 旧文件即将被删除，先清掉它们在 cache 里的块，避免之后复用路径时
    // 读到旧数据，也让内存占用及时释放。
    block_cache_->invalidate_files(old_paths);

    sstables_.clear();//这里只是释放内存中的对象，后续还要删除磁盘中的数据
    for (const auto& p : old_paths) {
        if (std::remove(p.c_str()) != 0) {
            // 删不掉不影响本次合并结果的正确性，但必须让人看见，
            // 不能又一次"静默失败"（和 fsync / CRC 的原则一致：出错就报）
            std::cerr << "[LSMTree] compact: failed to remove old sstable: "
                      << p << " (errno=" << errno << ")" << std::endl;
        }
    }

    if (merged_all_tombstones) {
        return 0;
    }
    //再把当前compact数据压入buffer pool
    sstables_.push_back(std::move(compacted));

    return sstables_.size();
}

// ============================================================================
// RangeScan Iterator — PIMPL 方法转发
// ============================================================================
LSMTree::Iterator::Iterator() : impl_(nullptr) {}
LSMTree::Iterator::Iterator(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}
LSMTree::Iterator::~Iterator() = default;
LSMTree::Iterator::Iterator(Iterator&&) noexcept = default;
LSMTree::Iterator& LSMTree::Iterator::operator=(Iterator&&) noexcept = default;

bool LSMTree::Iterator::valid() const {
    return impl_ && impl_->valid_flag;
}

void LSMTree::Iterator::next() {
    if (impl_) impl_->advance();
}

std::string LSMTree::Iterator::key() const {
    return impl_ ? impl_->current_key : std::string{};
}

std::string LSMTree::Iterator::value() const {
    return impl_ ? impl_->current_value : std::string{};
}

// ============================================================================
// 范围查询 — 创建合并 MemTable + SSTable 的迭代器
// ============================================================================
LSMTree::Iterator LSMTree::scan(const std::string& start_key) const {
    auto impl = std::make_unique<Iterator::Impl>(
        *memtable_, sstables_, start_key
    );
    return Iterator(std::move(impl));
}

BlockCache::Stats LSMTree::block_cache_stats() const {
    return block_cache_->stats();
}

} // namespace lsm
