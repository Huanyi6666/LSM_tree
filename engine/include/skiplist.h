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
// 1. 每个节点有 N 层"向前指针"（forward pointers），N 由随机数决定
// 2. 第 0 层是完整的链表（包含所有节点），第 1 层跳过一些，越往上跳过越多
// 3. 查找时从最高层开始向右走，走不动了就降一层 → 平均 O(log n)
// 4. 用"随机化"替代"复杂平衡操作"
//
// 跳表比红黑树更适合做存储结构
// - SkipList 天然有序，遍历极简单（就是走第 0 层链表）
// - 实现简单，无需旋转/染色
// - 并发友好，加锁相对简单
// - flush操作直接走skip_list的 level 0 就行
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
        Node* forward[1];  // 占位哨兵(这里如果不做数组就无法正确设置节点的level)
        //因为结构体在定义时其内存大小必须被明确指定，而level的大小是不定的，需要后续指定大小
        //所以这里用一个数组，在skiplist.h中的实现是通过char*分配计算好的节点内存
        //就可以通过数组读索引的方式去读取每一层的前向指针
        //初始化Node
        Node(const K& k, const V& v, int lv)
            : key(k), value(v), level(lv) {}
    };

    // ---- 成员变量 ----
    Node* head_;              // 哨兵头节点(空节点，其意义是在删除头节点后不会导致丢失整个数据链)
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
    //增删查，看似没有改实则put就等价改操作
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
// 具体实现
// 模板类的实现必须写在头文件中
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
    // 层数为 max_level_，保证头节点覆盖所有可能的层
    head_ = create_node(K(), V(), max_level_);
}

// ---- 析构 ----
template <typename K, typename V>
SkipList<K, V>::~SkipList() {
    Node* current = head_;
    //高度和节点个数无关，高度是节点的属性
    while (current != nullptr) {
        //因为forward[0]相当于所有节点直接顺序遍历的结果，所以直接按[0]逐一delete即可
        Node* next = current->forward[0];
        //删掉节点数据
        current->~Node();
        //释放raw的内存
        delete[] reinterpret_cast<char*>(current);  // 因为是手动分配内存
        current = next;
    }
}

// ---- 创建节点 ----
template <typename K, typename V>
typename SkipList<K, V>::Node*
SkipList<K, V>::create_node(const K& key, const V& value, int level) {
    // (重复解释一下)这里用 operator new + placement 来手动管理内存
    // 因为 forward 数组的长度是变长的 (level 个指针)
    // 不能用简单的 new Node(...)，因为 sizeof(Node) 只包含 1 个指针

    //  当前节点大小为kv键值对的大小和level-1个指向节点指针的大小
    size_t node_size = sizeof(Node) + (level - 1) * sizeof(Node*);
    //在raw地址扩展node_size大小的内存
    char* raw = new char[node_size];
    //在raw这个位置初始化一个node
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
    //其意义是给插入/删除用：改写第i层链表时，要知道前驱prev[i]是谁，才能更新它的forward
    Node* x = head_;
    int level = current_max_level_ - 1;

    while (true) {
        // 在当前层尽可能向右走：找到 < key 的最后一个节点
        // next指向下一个节点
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
        // 经典链表插入：自己的forward继承prev的forward
        new_node->forward[i] = prev[i]->forward[i];
        //prev的forward指向自己
        prev[i]->forward[i] = new_node;
    }
    ++size_;
}

// ---- 查询 ----
//引用传参，可以改变value
template <typename K, typename V>
bool SkipList<K, V>::get(const K& key, V& value) const {
    //通过find找到节点
    Node* x = find_greater_or_equal(key, nullptr);
    //若这个节点不为空且值和查询的key相同则返回true表示找到了
    if (x != nullptr && x->key == key) {
        //这里改变了传参的value不是无意义，通过比较原本的value和传入的value计算差值改变内存大小
        value = x->value;
        return true;
    }
    //反之返回flase表示自己没找到
    return false;
}

// ---- 删除 ----
template <typename K, typename V>
bool SkipList<K, V>::remove(const K& key) {
    //准备prev并且找到>=key的第一个节点
    Node* prev[max_level_];
    Node* x = find_greater_or_equal(key, prev);
    //若不存在这个节点则不做操作
    if (x == nullptr || !(x->key == key)) {
        return false;  // key 不存在返回flase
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
    x->~Node();
    delete[] reinterpret_cast<char*>(x);
    --size_;
    return true;
}

// ---- 存在性检查 ----
//其实和get差不多，get会具体把值找出来，这个不会
template <typename K, typename V>
bool SkipList<K, V>::contains(const K& key) const {
    Node* x = find_greater_or_equal(key, nullptr);
    return x != nullptr && x->key == key;
}

// ============================================================================
// 迭代器实现 (用于顺序遍历)
// ============================================================================
//构造函数
template <typename K, typename V>
SkipList<K, V>::Iterator::Iterator(const SkipList* list)
    //初始化list为传参的skiplist
    : list_(list)
    //初始化当前节点为forward[0]
    , current_(list->head_->forward[0])  // 从第一个真实节点开始
{}
//valid验证，若current不为空则有效
template <typename K, typename V>
bool SkipList<K, V>::Iterator::valid() const {
    return current_ != nullptr;
}
//next操作，将current后推
template <typename K, typename V>
void SkipList<K, V>::Iterator::next() {
    if (current_ != nullptr) {
        current_ = current_->forward[0];  // 沿第 0 层前进
    }
}
//定位key
template <typename K, typename V>
void SkipList<K, V>::Iterator::seek(const K& key) {
    // 利用 SkipList 的查找能力，O(log n) 定位到第一个 ≥key 的节点
    current_ = list_->find_greater_or_equal(key, nullptr);
}
//返回current的键
template <typename K, typename V>
const K& SkipList<K, V>::Iterator::key() const {
    return current_->key;
}
//返回current的值
template <typename K, typename V>
const V& SkipList<K, V>::Iterator::value() const {
    return current_->value;
}
