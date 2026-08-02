#pragma once

#include <cstddef>    // size_t
#include <cstdint>    // uint64_t
#include <cstring>    // memcpy, strcmp
#include <random>     // mt19937, uniform_int_distribution
#include <string>     // std::string
#include <vector>     // std::vector

// ============================================================================
// SkipList<K, V> — 概率平衡的有序键值结构
//
// 【你需要理解的核心概念】
// 1. 每个节点有 N 层"向前指针"（forward pointers），N 由随机数决定
// 2. 第 0 层是完整的链表（包含所有节点），第 1 层跳过一些，第 2 层跳过更多
// 3. 查找时从最高层开始向右走，走不动了就降一层 → 平均 O(log n)
// 4. 这是一种用"随机化"替代"复杂平衡操作"的策略
//
// 【为什么 LSM-Tree 选 SkipList 而不是红黑树？】
// - SkipList 天然有序，遍历极简单（就是走第 0 层链表）
// - 实现简单，没有旋转/染色操作
// - 并发友好（LevelDB 甚至做了无锁的 SkipList）
// - 在 MemTable 刷盘时我们需要顺序遍历，SkipList 直接走 level 0 就行
// ============================================================================
//类模板，使lsm能支持多类型的数据而不需要重复设计支持int/float等类型的引擎
template <typename K, typename V>//将数据类型定义为KV分别代表键与值
class SkipList {
private:
    // ---- 内部节点定义 ----
    // 【知识点】Node 必须定义在 Iterator 之前
    // 因为 Iterator 的成员是 Node* — 编译器需要先"见过"Node 才能理解 Node*
    struct Node {
        K key;
        V value;
        int level;
        Node* forward[1];  // 占位哨兵
        //初始化Node
        Node(const K& k, const V& v, int lv)
            : key(k), value(v), level(lv) {}
    };

    // ---- 成员变量 ----
    Node* head_;              // 哨兵头节点（不存数据）
    int max_level_;           // 最大允许层数
    double probability_;      // "晋升"概率 (典型值 0.5 或 0.25)
    int current_max_level_;   // 当前实际最高层数
    size_t size_;             // 元素总数
    std::mt19937 rng_;        // 生成随机比特流
    std::uniform_real_distribution<double> dist_;//生成随机数(根据上面得到的随机比特流生成)

    // ---- 内部方法 ----
    int random_level(); //返回一个在1~max_level的int代表节点高度
    Node* create_node(const K& key, const V& value, int level);//创建节点，其包含kvlevel以及level个前向指针
    Node* find_greater_or_equal(const K& key, Node** prev) const;//找到比key小的第一个节点用于进行插入删除操作

public:
    // ---- 构造与析构 ----
    //这里用explicit保证显式调用
    explicit SkipList(int max_level = 16, double probability = 0.5);
    ~SkipList();

    // ---- 核心操作 ----
    //增删查，没有改因为这时lsmtree，追加写而不是就地写
    void put(const K& key, const V& value);
    bool get(const K& key, V& value) const;
    bool remove(const K& key);
    bool contains(const K& key) const;

    // ---- 遍历迭代器 ----
    class Iterator {
    public:
        explicit Iterator(const SkipList* list);
        bool valid() const;
        void next();
        const K& key() const;
        const V& value() const;
        // 定位到第一个 ≥ key 的节点（O(log n)）
        void seek(const K& key);
    private:
        const SkipList* list_;
        Node* current_;
    };

    // ---- 工具 ----
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
};

// ============================================================================
// 实现
// 【知识点】模板类的实现通常写在头文件中
// 因为编译器在实例化模板时需要看到完整定义，不能只看到声明
// ============================================================================

// ---- 构造 ----
template <typename K, typename V>
SkipList<K, V>::SkipList(int max_level, double probability)
    : max_level_(max_level)
    , probability_(probability)
    , current_max_level_(1)
    , size_(0)
    , rng_(std::random_device{}())
    , dist_(0.0, 1.0)
{
    // 创建哨兵头节点，key 和 value 使用默认构造
    // 层数为 max_level_，这样头节点覆盖所有可能的层
    head_ = create_node(K(), V(), max_level_);
}

// ---- 析构 ----
template <typename K, typename V>
SkipList<K, V>::~SkipList() {
    Node* current = head_;
    //高度和节点个数无关，高度是节点的属性
    while (current != nullptr) {
        Node* next = current->forward[0];
        delete[] reinterpret_cast<char*>(current);  // 因为用了手动分配内存
        current = next;
    }
}

// ---- 创建节点 ----
template <typename K, typename V>
typename SkipList<K, V>::Node*
SkipList<K, V>::create_node(const K& key, const V& value, int level) {
    // 【知识点】这里用 operator new + placement 来手动管理内存
    // 因为 forward 数组的长度是变长的 (level 个指针)
    // 不能用简单的 new Node(...)，因为 sizeof(Node) 只包含 1 个指针
    //
    // 内存布局:
    // ┌──────────┬─────────────────────────────────────┐
    // │ key, val │ forward[0] forward[1] ... forward[N]│
    // └──────────┴─────────────────────────────────────┘
    //  ↑ sizeof(Node)  ↑ 额外 (level-1) * sizeof(Node*)

    //  当前节点大小为kv键值对的大小和level-1个向后节点指针的大小
    size_t node_size = sizeof(Node) + (level - 1) * sizeof(Node*);
    //在raw这个地址创建一个node并且给其中kv,level都赋值
    //再把其forward指针全置空作为初始化
    char* raw = new char[node_size];
    Node* node = new (raw) Node(key, value, level);

    // 把所有 forward 指针初始化为 nullptr
    for (int i = 0; i < level; ++i) {
        node->forward[i] = nullptr;
    }
    return node;
}

// ---- 随机层数生成 ----
template <typename K, typename V>
int SkipList<K, V>::random_level() {
    // 节点高度的随机生成，生成概率基于probability
    int level = 1;
    // 这里的dist_(rng_)会在0~1随机分布
    while (dist_(rng_) < probability_ && level < max_level_) {
        ++level;
    }
    return level;
}

// ---- 查找 ≥key 的第一个节点（核心内部方法）----
template <typename K, typename V>
typename SkipList<K, V>::Node*
SkipList<K, V>::find_greater_or_equal(const K& key, Node** prev) const {
    //参数这里的prev是一个数组，用于记录在查找key过程中每一层最后一个小于key的节点地址
    Node* x = head_;
    int level = current_max_level_ - 1;

    while (true) {
        // 在当前层尽可能向右走：找到 < key 的最后一个节点
        // next指向当前节点
        Node* next = x->forward[level];
        if (next != nullptr && next->key < key) {
            x = next;  // 继续向右
        } else {
            // 走到key前一个最近节点后，把这个节点的地址放入prev数组中记录
            if (prev != nullptr) {
                prev[level] = x;
            }
            if (level == 0) {
                return next;  // 返回 ≥key 的第一个节点 (或 nullptr)
            }
            --level;
        }
    }
}

// ---- 插入 ----
template <typename K, typename V>
void SkipList<K, V>::put(const K& key, const V& value) {
    // prev[i] = 在第 i 层，key 应该插在哪个节点后面
    Node* prev[max_level_];
    //找到比key小的前一个节点
    Node* x = find_greater_or_equal(key, prev);

    // 情况 1: key 已存在 → 更新 value
    if (x != nullptr && x->key == key) {
        x->value = value;
        return;
    }

    // 情况 2: key 不存在 → 插入新节点
    int level = random_level();
    if (level > current_max_level_) {
        // 新节点层数超过当前最高层，则超出层的head指向新节点
        for (int i = current_max_level_; i < level; ++i) {
            prev[i] = head_;
        }
        current_max_level_ = level;
    }

    // 创建新节点并插入各层链表
    Node* new_node = create_node(key, value, level);
    for (int i = 0; i < level; ++i) {
        // 经典链表插入：new -> prev[i] 的 next；prev[i] -> new
        new_node->forward[i] = prev[i]->forward[i];
        prev[i]->forward[i] = new_node;
    }
    ++size_;
}

// ---- 查询 ----
template <typename K, typename V>
bool SkipList<K, V>::get(const K& key, V& value) const {
    Node* x = find_greater_or_equal(key, nullptr);
    if (x != nullptr && x->key == key) {
        value = x->value;
        return true;
    }
    return false;
}

// ---- 删除 ----
template <typename K, typename V>
bool SkipList<K, V>::remove(const K& key) {
    Node* prev[max_level_];
    Node* x = find_greater_or_equal(key, prev);

    if (x == nullptr || !(x->key == key)) {
        return false;  // key 不存在
    }

    //把它在每一层前一个节点的forward改为自己的forward
    for (int i = 0; i < x->level; ++i) {
        if (prev[i]->forward[i] == x) {
            prev[i]->forward[i] = x->forward[i];
        }
    }

    // 更新当前最高层数：如果 head 的高层没有后继了就降
    while (current_max_level_ > 1 &&
           head_->forward[current_max_level_ - 1] == nullptr) {
        --current_max_level_;
    }

    delete[] reinterpret_cast<char*>(x);
    --size_;
    return true;
}

// ---- 存在性检查 ----
template <typename K, typename V>
bool SkipList<K, V>::contains(const K& key) const {
    Node* x = find_greater_or_equal(key, nullptr);
    return x != nullptr && x->key == key;
}

// ============================================================================
// 迭代器实现 (用于顺序遍历)
// ============================================================================

template <typename K, typename V>
SkipList<K, V>::Iterator::Iterator(const SkipList* list)
    : list_(list)
    , current_(list->head_->forward[0])  // 从第一个真实节点开始
{}

template <typename K, typename V>
bool SkipList<K, V>::Iterator::valid() const {
    return current_ != nullptr;
}

template <typename K, typename V>
void SkipList<K, V>::Iterator::next() {
    if (current_ != nullptr) {
        current_ = current_->forward[0];  // 沿第 0 层前进
    }
}

template <typename K, typename V>
void SkipList<K, V>::Iterator::seek(const K& key) {
    // 利用 SkipList 的查找能力，O(log n) 定位到第一个 ≥key 的节点
    current_ = list_->find_greater_or_equal(key, nullptr);
}

template <typename K, typename V>
const K& SkipList<K, V>::Iterator::key() const {
    return current_->key;
}

template <typename K, typename V>
const V& SkipList<K, V>::Iterator::value() const {
    return current_->value;
}
