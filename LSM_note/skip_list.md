跳表的数据结构可以拆分为跳表,节点,增删查改与迭代器
# 节点
节点包含KV,level与一个节点指针数组，level是为forward服务的，因为结构体在定义时其内存大小必须被明确指定，而forward的元素个数是不定的，需要后续指定大小，所以这里就用数组存储，并且通过char\*分配计算好的节点内存就可以通过数组读索引的方式去读取每一层的前向指针
值得一提的是这里全是用的模板因为输入的数据类型不定，模板能省去高度重复的定义操作
# 跳表
跳表维护了一个哨兵头节点(其拥有max_level的高度但是除了forward以外数据全为空)，最大高度max_level,晋升高度概率probability以及当前实际高度(用于增删查改)，元素总数size(牺牲O(1)的内存换O(1)的size查询效率)，以及两个用于晋升的变量。
接下来说说整个跳表的结构，有一个默认最大高度的哨兵头节点，其意义是维护整个跳表的头部，防止增删查改使得跳表消失，也能服务于查找(若prev为head_则说明其前面没有实际意义上的node)，每个节点会在forward\[0]上顺序相连，之后的forward则会因probability相连，也会导致层数越高，该层拥有的节点越少，从高到低查询能有效降低查询时间。
# 增删查改
实际上增和改是一个操作，通过find_greater_or_equal找到>=key的第一个节点并且维护每个level上的前驱给增删改操作，其实有点像链表那一套增删查改，根据前驱的数据改动自己的forward并改动前驱的forward，删除操作在lsm里没有用到，因为要维护删除操作的写入，所以使用墓碑值的写入取代删除操作，这是追加写的特性，但是为封装还是做了完整实现，并且在读的时候发现一个不小的问题：
当初分配节点的时候，我们是分配了一个大小为sizeof(node)+(level-1)\*sizeof(\*node)的char\*，此后我们直接free了这个char但是没有/~node，这带来一个潜在的问题就是当KV过大的时候会做一个指针，具体的string KV会被放在堆缓冲区，而我们free了这个char却没有删除掉缓冲区中的数据，这就会导致内存泄漏。
# 迭代器
其只包含两个具体的变量，一个是迭代的对象skip_list另一个是迭代指向的当前节点current，其余都是function，其实现都很简单，valid检验current是否为空，next后推current，seek定位key，key和value返回current的kv

# 相关问题
**A1.** `struct Node { K key; V value; int level; Node* forward[1]; }` —— 为什么 `forward` 是**长度 1 的数组**而不是 `Node* forward` 单个指针？为什么不能用普通的 `new Node(key, value, level)` 分配？
A:因为forward存在多层，其需要若干个前向指针，而不是单个。如果用new node分配，forward会导致越界，所以这里要implacement手动分配内存
**A2.** `create_node` 分配 `sizeof(Node) + (level - 1) * sizeof(Node*)` 字节。为什么是 `level - 1` 而不是 `level`？（提示：想想 `sizeof(Node)` 里已经包含了什么）
A:sizeof(node)里包含了一个forward\[1]也就是一层的数据，所以这里要追加level-1对应节点指针的大小
**A3.** 哨兵头节点 `head_` 为什么必须存在？假设删掉它，插入代码的哪一行会立刻出问题？
A:我们需要一个max_level高度的头节点给增删查改服务，如果没有这个头节点，将无法查询每一个level上的第一个节点，因为head_->forward\[x]指向了level上的第一个节点
## B. 查找与插入

**B1.** `random_level()` 返回的层数服从什么分布？p = 0.5 时期望层数是多少？这个期望值和 `max_level` 有关系吗？
A:这个数学上的问题我并没有细究，p=0.5意思就是在本层的基础上，向上拓展一层level的概率为50%，当n为层数时，该层的概率为0.5$^{n-1}$
**B2.** `find_greater_or_equal` 从 `current_max_level_ - 1` 开始向下查。为什么不用 `max_level_ - 1` 开始？（`current_max_level_` 存在的意义是什么？谁在维护它？）
A:当实际层数没有到达max_level时从max_level-1开始查询没有意义，因为这之间的层没有任何有效forward节点相连，Skip_list中有专门的变量用于维护current_level
**B3.** `put` 插入新节点时，如果 `level > current_max_level_`，为什么要写 `for (int i = current_max_level_; i < level; ++i) prev[i] = head_;`？不填这几格会怎样？
A:指明这些level的前驱节点是哨兵节点，不填写的话在返回时就无法维护这些level上哨兵节点的连接关系
**B4.** 插入循环里 `new_node->forward[i] = prev[i]->forward[i]; prev[i]->forward[i] = new_node;` —— 为什么不需要担心 `prev[i]` 是 `nullptr`？（理论上什么保证了它永远有效？）
A:哨兵节点的存在保证了prev\[i]必然不为nullptr
## C. 删除与边界

**C1.** `remove` 里有一行 `if (prev[i]->forward[i] == x)` 判断。在正确维护的不变量下，这个判断是**恒真**的。为什么？什么不变量保证了 `prev[i]->forward[i]` 一定等于 `x`？
A:前面有一个if判断排除了x不为nullptr的情况，此时prev\[i]是前驱节点，其forward\[i]就是自身节点也就是x所以判断是恒真的
**C2.** `remove` 之后用 `while` 收缩 `current_max_level_`，为什么是 `while` 而不是 `if`？
A我们没有记录current_secondmax_level，所以要while逐一判断current_max_level变动到第几层了，删除操作之后我们head_\[level]->forward不为nullptr则说明level没有变动，反之逐一降低level直到它不为nullptr
**C3.** 释放节点为什么必须是 `x->~Node()` + `delete[] (char*)x` 两步？如果 K/V 是 `int`，直接 `delete[]` 有问题吗？如果 key 是短字符串（SSO 内）呢？
这个在我的笔记中有提到，如果KV是int或者短字符串，delete没有问题，因为数据没有在堆缓冲区存储
## D. 综合（和 LSM 的接口）

**D1.** MemTable 底层选跳表而不是红黑树 / B+ 树，至少给出 2 个理由，其中至少 1 个要和你这个 LSM 引擎的**具体需求**挂钩（不是泛泛说"跳表实现简单"）。
A:
1.Flush写入需要有序写入，跳表level0就是顺序读，而B树红黑树要中序遍历才能得到顺序读
2.LSM为写多读少的情况服务，
**D2.** 跳表查找平均 O(log n)，但**最坏**情况是什么？什么样的输入能让它退化？退化的概率有多大？（提示：回到 B1 的随机源）
A最坏情况就是要查询的节点level=1，此时就需要走遍所有level来找到结果，两种情况会使得查询退化，一种是所有节点level，一种是所有节点level为1，此时查询就变成O(n)
**D3.** Iterator 直接沿 `forward[0]` 走就能输出有序结果。如果插入时 key 是乱序的，迭代器输出还会有序吗？为什么？
A会的，因为插入操作是有序插入，会维护整个skip_list的数据