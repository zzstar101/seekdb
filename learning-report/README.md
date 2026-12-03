# 当关系引擎遇上高维向量与异步 AI 列：多模数据库内核学习报告

做 AI 应用久了，很容易默认采用“关系库存业务元数据 + 外挂向量库做检索 + 业务脚本调模型同步”的三件套架构。但落到电商商品搜索、企业知识库、智能客服或图文素材管理等真实负载后，只要同时遇上高频流式写入、严格租户/权限过滤和百毫秒级多模态推理，这套拼装架构处处都在漏水：业务库提交了但向量库还没同步、回滚了却残留幽灵向量、过滤条件一严召回直接归零。

系统梳理 `seekdb`、`PostgreSQL`、`Milvus`、`Qdrant`、`VSAG`、`Qwen3-VL` 和 `Pixeltable` 等项目后，我最大的认知转变是：多模 AI 原生数据库最难的根本不是“在表里加一个 `VECTOR` 类型算余弦相似度”，而是**在同一套存储、事务和执行引擎里，协调三种量级完全不同的时间尺度**：

1. **在线业务事务提交（`µs–ms` 级）**：必须守住 ACID、行级并发与低写延迟；
2. **多模索引维护（`ms` 级）**：需在持续写入下保住高维向量图与倒排索引的召回、吞吐与 P99 稳定；
3. **外部多模态模型推理（`100ms–s` 级）**：耗时高出两三个数量级，且必然伴随超时、429 限流、失败与乱序返回。

本报告沿着这三条时间线，围绕**关系数据库内核**、**向量检索原理**与**多模 AI 列及并发一致性**三个方向，整理我的核心理解与工程权衡。

![多模 AI 原生数据库核心架构](images/01-multimodal-kernel-arch.png)

## 目录

- [一、关系数据库的理解：可靠持久化、查询优化与并发底盘](#一关系数据库的理解可靠持久化查询优化与并发底盘)
  - [1.1 存储与持久化：页式 B+Tree 与 LSM-Tree 的放大权衡](#11-存储与持久化页式-btree-与-lsm-tree-的放大权衡)
  - [1.2 SQL 执行全链路：声明式查询到多模代价优化](#12-sql-执行全链路声明式查询到多模代价优化)
  - [1.3 索引机制：B+Tree 的回表代价与全文倒排的 BM25](#13-索引机制btree-的回表代价与全文倒排的-bm25)
  - [1.4 事务与并发控制：MVCC 快照读 vs 当前读，以及写写冲突](#14-事务与并发控制mvcc-快照读-vs-当前读以及写写冲突)
  - [1.5 日志及故障恢复：WAL 与 ARIES 为何先重放再撤销](#15-日志及故障恢复wal-与-aries-为何先重放再撤销)
- [二、向量数据库的理解：空间几何、容量算账与流式稳定性](#二向量数据库的理解空间几何容量算账与流式稳定性)
  - [2.1 Embedding、向量空间与归一化后的等价优化](#21-embedding向量空间与归一化后的等价优化)
  - [2.2 精确检索与近似检索（ANN）：索引家族、量化精排与内存账](#22-精确检索与近似检索ann索引家族量化精排与内存账)
  - [2.3 标量过滤与混合检索：解决召回塌陷与分数异构](#23-标量过滤与混合检索解决召回塌陷与分数异构)
  - [2.4 Recall、QPS 与 P99 的关系：静态调参与流式并发读写](#24-recallqps-与-p99-的关系静态调参与流式并发读写)
- [三、多模 AI 方向的理解：图文检索链路与异步 AI 列状态机](#三多模-ai-方向的理解图文检索链路与异步-ai-列状态机)
  - [3.1 多模态 AI 列与基础检索：图文向量生成、索引、过滤与融合](#31-多模态-ai-列与基础检索图文向量生成索引过滤与融合)
  - [3.2 AI 列并发维护与恢复：把外部推理关进确定性状态机](#32-ai-列并发维护与恢复把外部推理关进确定性状态机)
- [四、小结](#四小结)
- [五、参考资料与延伸阅读](#五参考资料与延伸阅读)

---

## 一、关系数据库的理解：可靠持久化、查询优化与并发底盘

上层负载从经典 OLTP 演进到多模态 RAG 与 Agent 沙箱，但数据库底座决定可靠性的五根支柱从未改变：存储引擎怎么写盘、SQL 怎么变成物理算子、索引怎么加速定位、并发读写怎么互不破坏、断电后怎么精确恢复。

### 1.1 存储与持久化：页式 B+Tree 与 LSM-Tree 的放大权衡

内存掉电即失，磁盘随机 I/O 慢几个数量级，因此数据库在内存与磁盘间架起缓冲池（Buffer Pool / Block Cache），以固定大小的页或块管理数据。不同存储引擎的分水岭在于**修改数据时是“原地改旧页”还是“顺序写新块”**：

- **页式 B+Tree（以 PostgreSQL 为代表）**：数据以 8 KB 固定页存放在堆表和 B+Tree 索引页中，属于**原地更新（In-place Update）**——先落 WAL，再直接改内存里的目标页，后台异步刷盘。点查路径极短，但高频随机写会触发大量随机刷盘与索引页分裂；且 8 KB 数据页若刷到一半断电（操作系统通常按 4 KB 写盘）会产生“半页写（Torn Page）”，必须靠 Full Page Writes（检查点后首次改页把整页镜像写进 WAL）防损坏。
- **LSM-Tree（以 OceanBase / seekdb 为代表）**：干脆禁止原地修改磁盘旧文件。所有 `INSERT / UPDATE / DELETE` 均先顺序写 Redo Log，同时落在内存可写增量层 **MemTable**；写满冻结后，由后台分级 **Compaction** 合并为磁盘上不可变的只读 **SSTable**：
  - **Mini Compaction**：把冻结的 MemTable 快速转储为增量 SSTable，腾出内存；
  - **Minor Compaction**：合并多个增量 SSTable，控制增量文件数量；
  - **Medium / Major Compaction**：将增量层与既有基线整合成新的静态基线 SSTable，顺带物理清理旧版本与删除墓碑。
- **用大白话看懂 LSM-Tree 的“三大放大”**：天下没有免费的午餐，顺序写快的代价转移到了读取与后台整理上：
  - **读放大（Read Amplification）**：查 1 行数据时，可能需要同时翻 MemTable 和多层 SSTable 做多路归并（按 MVCC 快照版本挑出可见行），实际磁盘读取量远大于 1 行；工程上靠 **Bloom Filter**（读文件前先花几字节问一句“这个 key 是否**绝对不在**该 SSTable 里”，是就直接跳过）和 **Block Cache** 压低读放大。
  - **写放大（Write Amplification）**：同一行数据在 Mini → Minor → Major 多次 Compaction 中会被反复读出、归并再写盘，磁盘实际写入字节数高于用户写入量。
  - **空间放大（Space Amplification）**：未完成基线合并前，同一行的多个历史版本或删除墓碑会暂时占用额外磁盘空间。
- **不可变基线的架构红利**：因为 SSTable 只写新块、不覆写旧页，LSM-Tree 天然不怕原地半页写；更重要的是，只读静态基线让内核级 **Copy-on-Write（写时复制）** 顺理成章——这正是 `seekdb` 能做出 `FORK DATABASE / FORK TABLE`（零拷贝秒级建沙箱）、再配 `DIFF TABLE` 与 `MERGE TABLE` 供 Agent 安全试写和回滚的存储基础。

| 对比维度 | 页式 B+Tree（PostgreSQL） | LSM-Tree（OceanBase / seekdb） |
| :--- | :--- | :--- |
| **写入路径** | 写 WAL + 原地改内存页，脏页随机刷盘，高频随机写易页分裂 | 顺序写 Redo + 内存 MemTable 吸收，随机写摊平到后台分级 Compaction |
| **读路径与放大权衡** | 沿树高直接定位目标页，读放大低；随机写放大高 | MemTable + 多层 SSTable 多路归并，借 Bloom Filter 与 Block Cache 控读放大 |
| **MVCC 并发控制** | 堆表页内保留多版本元组（`xmin/xmax`），依赖后台 `VACUUM` 清理死元组 | 内存维护多版本链表 + 只读基线按版本号切快照，天然适配 COW 数据分支 |
| **故障恢复** | WAL + Full Page Writes 防半页写，按 LSN 重放 | 静态基线不可变，重启重放 Redo 恢复内存增量，Checkpoint 截断旧日志 |

### 1.2 SQL 执行全链路：声明式查询到多模代价优化

SQL 只声明“要什么结果”，不指定“怎么查”，引擎内部按五步完成翻译：

1. **词法/语法解析（Parser）**：把 SQL 文本拆成抽象语法树（AST），识别标准语法以及 `VECTOR(dim)`、`AI COLUMN`、`APPROXIMATE` 等扩展子句。
2. **语义绑定（Resolver）**：校验表名、列名、权限与类型约束；在多模引擎里还负责校验向量维度、模型注册状态、AI 列依赖关系以及禁止 AI 列循环依赖。
3. **逻辑优化（RBO）**：做等价逻辑改写，例如谓词下推（尽早滤掉无关行）、列裁剪（只读必要列）和子查询消除。
4. **物理代价优化（CBO）**：读取表行数、列基数（NDV）与直方图等统计信息，估算 I/O 与 CPU 代价，决定走索引还是全表扫描、关联选 Hash Join 还是 Nested Loop Join。
5. **物理执行器（Executor）**：经典**火山模型（Volcano）**每次向上吐 1 行，逻辑清晰但逐行函数调用开销大；现代引擎在批量过滤、聚合和向量距离计算场景转向**向量化执行**，一次吐出一批列式数据（Batch），对 CPU 缓存和 SIMD 指令更友好。

在多模混合检索里，**CBO 的选择率估计决定查询会不会翻车**：假设 SQL 同时带 `tenant_id = 7 AND price <= 300` 和向量排序——如果统计信息显示满足标量条件的只有 0.1%（几百行），先走 B+Tree 过滤再暴力精确算距离又快又 100% 准；但如果过滤后还剩 30%（几百万行），就必须走向量索引内嵌或迭代过滤路径。

### 1.3 索引机制：B+Tree 的回表代价与全文倒排的 BM25

多模数据库常在同一张表上维护三类索引（向量索引见第二章）：

- **B+Tree 索引**：矮胖的多路平衡树，单个数据页能塞下几百个键（高扇出），3–4 层就能索引上亿行；叶子节点用双向链表串联，兼顾等值点查与范围扫描（`BETWEEN`、`ORDER BY`）。两对关键概念必须分清：
  - **聚簇索引 vs 二级索引**：聚簇索引把整行数据存在主键树叶子节点；二级索引叶子只存索引列和主键值。
  - **回表 vs 覆盖索引**：走二级索引查到主键后，若 SQL 还要拿别的列，就得再查一次主键树（回表）；若要查的列全在二级索引里，免去回表就是覆盖索引。
- **全文倒排索引（Inverted Index）**：面对长文本，B+Tree 没法高效匹配任意词项。倒排索引先经分词器（含中文分词与领域自定义词典）切出词元（Term），反向建立 `Term → Posting List（文档 ID、词频、位置）` 映射，并用 **BM25** 打分：
  - **TF 词频饱和**：一个词出现 1 次到 5 次相关性明显涨，但出现 50 次不会线性涨 10 倍，防止堆词刷分；
  - **IDF 逆文档频率**：全库越生僻的词（如具体报错码、商品型号）权重越高，高频停用词权重趋近于 0；
  - **文档长度归一化**：避免长文仅靠字数多占便宜。
  因此查精确专有名词、SKU 编号、订单号或错误码时，全文倒排依然比纯语义向量更稳。

### 1.4 事务与并发控制：MVCC 快照读 vs 当前读，以及写写冲突

并发访问下，事务通过 **ACID** 兜住正确性：原子性（A）保证全成功或全回滚，持久性（D）保证提交后不丢，隔离性（I）防并发串台（避免脏读、不可重复读、幻读），三者共同支撑业务一致性（C）。

- **MVCC 与快照隔离（Snapshot Isolation）**：每行维护多版本链与提交版本号。读事务启动时取一个快照版本，只读早于该快照且已提交的版本，直接做到**读不阻塞写、写不阻塞读**。
- **必须分清“快照读”与“当前读”**：
  - 普通 `SELECT` 是**快照读**，读的是历史一致性视图；
  - `UPDATE`、`DELETE` 和 `SELECT ... FOR UPDATE` 是**当前读**，必须读取最新已提交版本并加行锁。
  - 快照隔离虽无脏读，但若两事务基于同一旧快照各自修改不同行，仍可能引发**写偏斜（Write Skew）**。这一区分直接决定后文异步 AI 列回写的正确性：**后台 Worker 回写前校验版本号（CAS），必须基于当前读加行锁，绝不能拿普通快照读做判断**。
- **写写冲突与死锁**：MVCC 不解决同一行的并发写竞争，写写冲突仍靠**两阶段行锁（2PL）**或提交期冲突检测排队；一旦出现循环等锁，内核通过等待图（Wait-for Graph）找环，回滚代价较小的事务解除死锁。

### 1.5 日志及故障恢复：WAL 与 ARIES 为何先重放再撤销

为了兼顾写入速度和断电不丢数据，引擎严守 **WAL（预写日志）**：脏页刷盘或返回提交成功前，对应 Redo 日志必先顺序落盘（工程上配合 Group Commit 批量刷盘提吞吐）。

经典 **ARIES** 恢复协议用定期检查点（Fuzzy Checkpoint）避免从头回放全部日志，重启时分三步闭环：

1. **Analysis（分析）**：从最近 Checkpoint 向后扫日志，摸清断电那一刻有哪些脏页还没刷盘、哪些事务还没提交，定出最早重放起点。
2. **Redo（重演历史）**：从起点按 LSN 顺序把所有已落盘日志原样重放——**包括崩溃时未提交事务的修改**，并通过比对页内 `PageLSN` 保证重复重放不出错。
3. **Undo（逆序回滚）**：把未提交事务的修改倒着撤回，且每撤一步都记一条**补偿日志（CLR）**。

很多人初学 ARIES 时会困惑：**为什么不直接跳过未提交事务，非要先 Redo 再 Undo？** 直觉其实很简单：先把磁盘现场精确复原到断电前的那一毫秒（Repeating History），后续按撤销链倒推才不会因为页状态错位而漏账；给撤销动作写 CLR 则是防止“撤到一半又断电”，重启后照着 CLR 接着往下撤，绝不重复回滚。后文异步 AI 列的崩溃恢复，正是这套“持久化记录 + Checkpoint 断点 + 幂等收敛”思路的直接延续。

---

## 二、向量数据库的理解：空间几何、容量算账与流式稳定性

关系引擎擅长精确值与范围查询，却没法理解“复古米色帆布包”和一张商品图在语义上有多像。向量检索的核心，是把非结构化语义投射成高维空间里的几何近邻搜索，并在内存预算、复杂过滤与流式读写并发下守住精度与延迟。

### 2.1 Embedding、向量空间与归一化后的等价优化

**Embedding（向量嵌入）**通过神经网络将文本、图片或图文片段压成固定长度的浮点数组（如 768 / 1024 / 1536 维），使语义接近的内容在空间里距离更近。三种常用相似度度量：

- **L2 欧氏距离**：$d_{L2}(a,b) = \|a - b\|_2 = \sqrt{\sum_i (a_i - b_i)^2}$，同时受方向与向量模长影响；
- **内积（Inner Product, IP）**：$\text{IP}(a,b) = a \cdot b = \sum_i a_i b_i$，常用于推荐召回与最大内积搜索；
- **余弦相似度（Cosine）**：$\cos(a,b) = \frac{a \cdot b}{\|a\|_2 \|b\|_2}$，只看夹角方向，不受模长干扰。

**一条极具价值的工程等价性**：如果入库和查询前统一对向量做 **L2 归一化**（使 $\|a\|_2 = \|b\|_2 = 1$，全部落在单位球面上），那么：

$$\|a - b\|_2^2 = \|a\|_2^2 + \|b\|_2^2 - 2(a \cdot b) = 2 - 2\cos(a, b)$$

此时 **L2 距离、内积和余弦相似度排出的 Top-K 顺序完全严格等价**。引擎可以直接用指令数最少、对 CPU SIMD（AVX-512 / NEON）最友好的内积算子代替余弦与开方，大幅省下距离计算开销。

### 2.2 精确检索与近似检索（ANN）：索引家族、量化精排与内存账

**精确检索（Flat KNN）**拿查询向量和全库 $N$ 条 $D$ 维向量挨个算距离，召回率 100%，复杂度 $O(N \cdot D)$。在高维空间里存在**维数灾难**（维度越高，点间距离越趋于接近，传统 KD-Tree / R-Tree 空间剪枝会退化成全表扫描）。哪怕用 FAISS 把矩阵计算压榨到 GPU，面对千万到十亿级低延迟在线请求依然难以承受。

因此在线系统普遍采用**近似最近邻（ANN）**，以 1%–5% 的极小召回折损换取几十到几百倍的速度提升。以 `seekdb` 底层集成的蚂蚁开源向量引擎 **VSAG**（覆盖图索引、稀疏索引、量化压缩与异步盘读）及业界主流实现为例，索引路线本质上是在**内存、召回、延迟与更新代价**四者间取舍：

- **IVF（倒排文件索引）**：用 K-Means 预先将向量聚类成 $N_{\text{list}}$ 个桶，查询只扫最近的 `nprobe` 个桶（如 `IVF_FLAT`、`IVF_PQ`）。建库快、追加更新友好，但落在桶边界附近的真近邻容易漏掉。
- **HNSW（分层可导航小世界图）**：构建类似跳表的多层近邻图——顶层稀疏负责跨区快速定位，底层包含全量节点做精细贪心搜索。核心调参为最大连边数 `M`、建图宽度 `ef_construction` 和查询宽度 `ef_search`。高召回与高 QPS 表现最好，最大痛点是图邻接表和原始向量常驻内存，极吃内存。
- **DiskANN（磁盘图索引）**：为了治 HNSW 的内存焦虑，把完整导航图和全精度向量放高速 NVMe SSD，内存里只放体积很小的压缩向量做导航，单机 64 GB 内存就能顶住十亿级向量检索。
- **量化压缩 + 原向量精排（破除内存墙的核心手段）**：
  - **SQ（标量量化）**：FP32 压成 INT8，省 **4×** 内存，精度损失很小（如 `HNSW_SQ`）；
  - **PQ（乘积量化）**：把长向量切成多段子向量各自聚类成码本，只存 1 字节码本编号，查表累加近似距离；
  - **BQ（二进制量化）**：按正负号压成 1 bit，省 **32×** 内存，位运算算汉明距离极快（如 `HNSW_BQ`）；
  - **RaBitQ**：普通 1-bit 量化直接按正负号截断，当各维数值分布不均时误差偏大；RaBitQ 先做一次随机正交旋转把各维能量打匀，再量化并保留修正系数，让极低比特压缩也能做到误差有界的无偏估距。
  - **粗筛 + 精排**：纯低比特量化存在召回天花板，所以线上通常先用量化索引快速多召回几倍候选（如目标 Top-10 先捞 Top-100），再读这 100 条的原始 FP32 向量精确重算距离排序，既省 4×–32× 内存，又把 Recall 拉回 95%–99%。

> **算一笔直观的单机内存账**：以 **1,000 万条 1024 维 FP32 向量**为例，仅原始向量就占 $10^7 \times 1024 \times 4\text{ B} \approx 40\text{ GB}$；叠加 HNSW 图（如 `M=16` 的多层邻接表与节点元数据）后，整套全精度图索引轻松吃掉 **50–60 GB** 内存。若改用 `HNSW_SQ`（INT8），向量体骤降至 **~10 GB**；若采用 `HNSW_BQ`（1-bit），内存里向量体仅需 **~1.25 GB**，全精度向量落盘仅在 Top-100 精排时按需读取——这就是为什么量化 + 精排几乎成了千万级以上向量库的标配。

### 2.3 标量过滤与混合检索：解决召回塌陷与分数异构

真实业务几乎没有纯向量查询，总要带着租户、权限、时间、价格或库存过滤，以及关键词精确匹配。这里有两个核心工程坑：

1. **标量过滤的两难（Post-filtering 塌陷 vs Pre-filtering 慢扫）**：
   - **后过滤（Post-filtering）**：先走向量图取 Top-K 再用标量条件筛。一旦过滤条件极严（选择率仅 1%），Top-20 筛完可能剩 0 条，**召回率直接塌陷**；
   - **前过滤（Pre-filtering）**：先按标量条件筛出位图再暴力算距离。过滤后若还剩几十万行，退化为全表慢扫。
   - **主流解法**：① **迭代式图扩展**（如 `pgvector` 0.8+ Iterative Index Scan，初筛不够数就自动沿图继续扩）；② **过滤感知与谓词无关图遍历**（如 `Qdrant` 靠 Payload 过滤索引动态选路，**ACORN** 则在图遍历时把不满足过滤条件的节点也当作跳板继续找邻居，在 1% 选择率下硬保住图连通性）；③ **关系 CBO 联合决策**（极低选择率走标量索引重算，中高选择率走向量图内嵌过滤）。
2. **多路混合检索与 RRF 融合**：
   - 语义向量擅长同义改写、模糊表达和跨模态匹配，全文倒排（BM25）擅长精确型号、专有名词和报错码。两者原始分数**量纲与分布完全不同**（BM25 无固定上界，余弦/L2 落在另一套区间），直接相加很容易被某一路极端分带偏。
   - 工程上常用 **RRF（倒数排名融合）**：干脆丢弃原始分值绝对量纲，只看各路排名累加：
     $$\text{Score}_{\text{RRF}}(d) = \sum_{i} \frac{w_i}{k + \text{rank}_i(d)} \quad (\text{常取 } k = 60)$$
   - RRF 对异常高分不敏感、无需为不同语料反复调校准权重；需要更高精度时，再把 RRF 合并出的 Top-20～50 候选送进 **Cross-Encoder Reranker** 做精排。

### 2.4 Recall、QPS 与 P99 的关系：静态调参与流式并发读写

谈向量性能必须把 **Recall、QPS、P99** 放在一起看，而且要分清**静态只读**和**流式读写**两套完全不同的瓶颈：

- **静态只读负载**：数据规模和内存固定时，调大 `ef_search` 或 `nprobe` 会增加访问节点数、距离计算量及内存随机访问导致的 L3 Cache Miss（磁盘索引还会放大随机 SSD 读），表现为 **Recall 上升、QPS 下降、P99 非线性抬升**。因此**不标定同一 Recall 目标线，单独比较 QPS 或 P99 没有工程意义**。
- **流式并发读写负载**：在 Agent 记忆写入或实时商品上架等“边写边查”场景下，真正把 P99 拉爆的往往不是查询参数，而是**把同步构建 HNSW 图塞进写事务路径，并与并发读争抢全局图锁**。
- **同步 vs 异步向量索引的显式取舍（以 seekdb 为例）**：
  - **同步模式**：索引随基表事务同步更新，提交即立即可查，强可见性，适合写入速率可控、强依赖写后立查的场景；
  - **异步模式**：写事务只管提交基表和 Redo 日志立刻返回，后台变更流异步更新 **Delta 增量图**，查询时细粒度并发检索 **Delta 增量图 + Snapshot 稳定图** 合并 Top-K（配合 Delete Bitmap 屏蔽失效向量）。异步模式明确存在最终一致窗口，应用若在某步强依赖最新向量结果，可主动调用 `DBMS_INDEX_MANAGER.REFRESH()`（或 SDK `refresh_index()`）推进追平，把一致性选择权显式交给业务。

![Recall QPS P99 权衡机制与流式并发实测](images/02-vector-tradeoff-benchmark.png)

如图 2 右侧所示，在 seekdb 公开可复现的流式基准条件下（**Cohere 768 维 1,000 万规模，`M=16, ef_construction=256, ef_search=200`，500 行/秒持续写入 + 5/10 并发查询，16 vCPU / 64 GiB**），异步双层索引把并发写入前后的 P99 控制在 **19.7 ms → 21.7 ms（仅 1.1× 变化）**，查询吞吐约 **1,523 QPS**（约为 Elasticsearch 的 3.2×、Milvus 的 10.7×）。在线写查并存时，索引并发解耦架构对尾延迟的决定作用远大于单点算子微调。

| 引擎 / 算法库 | 核心定位 | 工程长板 | 主要取舍 |
| :--- | :--- | :--- | :--- |
| **seekdb** | MySQL 兼容 AI 原生多模库（嵌入式 / 服务器） | 同表统一事务管理关系+向量(VSAG)+全文+JSON；同步/异步双层向量索引 + `HYBRID_SEARCH` + COW 沙箱 | 省掉跨库同步与双写一致性烦恼，契合 Agent 记忆、RAG 与混合过滤业务 |
| **Milvus** | 云原生分布式向量库 | 存算分离、GPU 异构加速、DiskANN / SCANN 等索引齐全 | 十亿级独立向量大集群首选，但分布式组件链较重，非完整关系事务库 |
| **Qdrant** | Rust 专用在线向量引擎 | Payload 过滤丝滑，BQ/PQ 量化压缩率高，原生支持多向量 | 独立在线向量检索与内存成本极优，复杂关系关联与事务需外接关系库 |
| **pgvector** | PostgreSQL 原生扩展 | 共享 PG 事务与 WAL，零外部同步，0.8+ Iterative Scan 补过滤短板 | 存量 PG 中小规模接入成本最低，超高流式并发写与水平扩展受限 |
| **FAISS / VSAG** | 底层 C++ 向量算法库 | FAISS 强在 GPU 批处理；VSAG 强在图索引、RaBitQ 与稀疏检索 | 专注极致召回与指令吞吐，不负责事务持久化、SQL 优化与服务治理 |

---

## 三、多模 AI 方向的理解：图文检索链路与异步 AI 列状态机

把关系事务和向量索引打通后，多模数据库最后也是最硬核的一关，是把**多模态特征生成（图文向量 / 结构化标签）**收进数据层，同时扛住外部模型的慢推理、限流、乱序和崩溃。

### 3.1 多模态 AI 列与基础检索：图文向量生成、索引、过滤与融合

#### 1. 跨模态表征演进与文档多模态的存储账
早年 **CLIP** 用双塔对比学习（图像塔 + 文本塔把匹配图文对拉近）首次让“以文搜图”可用，但 77 token 文本窗口和双塔分离编码让它对复杂文档、表格、公式力不从心。新一代统一多模态表征（如 **Qwen3-VL** 与 **Qwen3-VL-Embedding / Reranker**）把文本、图片、文档截图和视频投进同一个高维语义空间（支持 32K 上下文与多语言），带来两个直接影响数据库设计的工程点：

- **MRL（套娃表示学习）**：训练时故意把核心语义优先浓缩到向量前几百维（如前 256 / 512 维）。数据库可只对低维截断向量建内存索引做粗排，精排时再读完整维度，弹性换取内存与精度，不必为了改维度重训模型。
- **文档多模态 RAG 的两条路线与存储算账**：
  - **深度解析派（如 RAGFlow）**：做 PDF 版面分析、表格还原和切块，好处是文本干净、引用可精确到段落，风险是 OCR 或版面解析一错，上游丢掉的信息后面永远找不回来；
  - **视觉直出派（VisRAG / ColPali）**：直接把整页 PDF 渲染成图喂给 VLM。**VisRAG** 每页产 1 个单向量，避开了 OCR 误差；但一页带密集小字表格的财报压成单个向量时，局部数字容易被平均糊掉。**ColPali** 因此把单页切成约 1,024 个图像块（Patch），每块留一个 128 维向量，查询时用 **Late Interaction（MaxSim）**——拿每个查询词去和页面里所有图像块算最大相似度再求和，细粒度定位极准。
  - **算一笔存储成本账**：100 万页 PDF，单向量（1024 维 FP16）全库仅约 $10^6 \times 1024 \times 2\text{ B} \approx 2\text{ GB}$；而 ColPali 多向量单页就占 $1024 \times 128 \times 2\text{ B} \approx 256\text{ KB}$，100 万页高达 **~250 GB**（差出两个数量级）。所以多向量方案落地数据库时，必须配合 BQ 压缩或冷热分层精算成本。

#### 2. 端到端图文检索与融合链路
以电商商品 / 图文素材表 `products`（同表存 `tenant_id / price / stock` 标量、`title / description` 文本、`image_url` 图片资源与 AI 派生列）为例：

![多模态图文 AI 列全链路](images/03-multimodal-hybrid-pipeline.png)

- **统一空间 vs 多列融合**：以文搜图 / 以图搜图场景可用统一跨模态模型（如 Qwen3-VL-Embedding）产出同空间图文向量列 `mm_emb`；若业务同时强依赖商品文本规格匹配和纯视觉外观相似，则可同表维护 `text_emb`、`image_emb` 与全文倒排，检索时多路召回再做 **RRF / 加权融合**。
- **强契约与端点解耦**：通过模型管理层（如 `DBMS_AI_SERVICE`）将逻辑模型名与外部服务 Endpoint 解耦，同时把 **`EmbeddingProfile`（模型版本、维度、归一化方式）** 固化为表级元数据强契约——不同模型或不同维度的向量绝不可混存于同一索引。

#### 3. 声明式建表与两类检索 SQL 的清晰边界
这里特别注意两个实战细节：
1. **避免“把图片 URL 当文本拼进向量模型”的常见误区**：如果写 `AI_EMBED(model, CONCAT(title, ' ', image_url))`，纯文本模型看到的只是 `"https://..."` 一串字母，根本没看到图片像素。文本 AI 列应基于文本字段派生；而真正的多模态视觉 AI 列，需通过结构化多模态输入协议（例如传 JSON/对象引用给多模态 Endpoint 解码视觉 Token）才能让模型真正“看图”。
2. **分清“标量过滤向量查询”与“多路混合融合检索”**：仅把 `MATCH...AGAINST` 放进 `WHERE` 子句只是拿全文做**布尔硬过滤**（既没利用 BM25 排序，又会把语义匹配但字面不重合的结果直接滤死）；真正的混合检索必须并行做向量召回 + 全文 BM25 召回，再经 RRF 融合和有限候选精排。

```sql
-- 1) 声明多模表与异步 AI 列（语义示意，以 seekdb MySQL 模式风格为例）
CREATE TABLE products (
  id          BIGINT PRIMARY KEY,
  tenant_id   BIGINT NOT NULL,
  category    VARCHAR(64),
  price       DECIMAL(10, 2),
  stock       INT,
  title       VARCHAR(256),
  description TEXT,
  image_url   VARCHAR(512),

  -- 纯文本摘要/标签派生列：仅依赖 title/description，改 price/stock 不触发重算
  tags_ai     JSON AI COLUMN (
    AI_COMPLETE('text_model', CONCAT('提取商品风格与材质标签(JSON)：', title, ' ', description))
  ) WITH (sync_mode = 'async', max_retries = 3),

  -- 跨模态图文向量列：以结构化多模态 payload 传给 VLM Embedding 端点解析图像像素与文本
  mm_emb      VECTOR(1024) AI COLUMN (
    AI_EMBED('mm_embed_model', JSON_OBJECT('text', CONCAT(title, ' ', description), 'image', image_url))
  ) WITH (sync_mode = 'async', max_retries = 3),

  FULLTEXT INDEX idx_ft_title (title, description),
  -- 注：2.1 节已证明归一化向量上 L2 / IP / Cosine 排序等价，此处沿用常见 L2 距离示意
  VECTOR INDEX idx_vec_mm (mm_emb) WITH (DISTANCE = l2, TYPE = hnsw_sq, LIB = vsag)
);

-- 2) 查询 A：标量过滤 + 单通道向量近似检索（如以文搜图 / 相似商品查找）
SELECT id, title, price,
       l2_distance(mm_emb, AI_EMBED('mm_embed_model', '复古米色帆布包')) AS dist
FROM products
WHERE tenant_id = 7 AND price <= 300 AND stock > 0
ORDER BY dist APPROXIMATE
LIMIT 20;

-- 3) 查询 B：多路混合检索链路语义示意（具体 JSON 参数随引擎版本与索引配置而异）
--    先标量过滤 → 向量与全文 BM25 并行召回 → RRF 融合 → 仅对 Top-20 候选做 AI_RERANK 精排
SET @hybrid_query = '{
  "filter": { "tenant_id": 7, "price": { "lte": 300 }, "stock": { "gt": 0 } },
  "query": {
    "vector":   { "column": "mm_emb", "query_text": "复古米色帆布包", "top_k": 50 },
    "fulltext": { "columns": ["title", "description"], "query_text": "帆布包 SKU-2026", "top_k": 50 }
  },
  "rank":   { "strategy": "rrf", "k": 60, "top_k": 20 },
  "rerank": { "model": "rerank_model", "top_k": 10 }
}';

SELECT id, title, price, tags_ai
FROM HYBRID_SEARCH('products', @hybrid_query);
```

这样做同时杜绝了**对未过滤大表逐行调外部 `AI_RERANK` / `AI_COMPLETE`** 的反模式：先用本地索引把百万行收敛到几十行，再把有限候选交给高成本重排模型。

---

### 3.2 AI 列并发维护与恢复：把外部推理关进确定性状态机

传统二级索引或生成列算一个值只需几微秒，放进主事务同步更新理所当然。但 AI 列要调外部模型，单次耗时 200ms–2s 且伴随限流超时——若塞进主表事务，行锁会被死死占住、连接池瞬间打满、死锁指数放大。**异步派生是唯一出路，但一旦异步，所有并发与恢复的边界坑都会找上门。**

![异步 AI 派生列内核状态机](images/04-async-ai-column-state-machine.png)

#### 1. 派生更新：精准触发与两种内核机制对比
- **什么变更该触发、什么必须跳过？**
  - **触发**：`INSERT`、**依赖列 `UPDATE`**（如 `description`、`image_url`），以及**主键变更**；
  - **为何主键变更也必须联动？** 在关系存储引擎内部，`UPDATE` 修改主键通常等价于 `DELETE 旧主键行 + INSERT 新主键行`。若后台任务表按主键路由，主键变更时不联动失效旧任务并重建新任务，会导致旧主键的悬空任务写回落空、新主键永久漏算。
  - **跳过与禁写**：更新无关列（如 `price`、`stock`）必须直接短路跳过，不白花模型算力；业务 SQL 禁止直接赋值覆写 AI 结果列，保证单一派生真相源。
- **两种内核异步派生路径的工程取舍**：

| 对比维度 | 路径 A：同事务持久化任务表（Transactional Outbox） | 路径 B：订阅已提交 Redo / Change Stream（CDC） |
| :--- | :--- | :--- |
| **实现方式** | 主表 DML、状态置 `PENDING`、旧结果失效与写任务表全部纳入**同一业务事务** | 主表仅写业务行与版本号；后台消费端订阅已提交日志流抽取事件 |
| **事务一致性** | **强原子**：提交即任务落盘，回滚即任务消失，天然共享 WAL 与 MVCC | 需严守只消费已提交日志，并独立维护消费位点（Checkpoint SCN） |
| **写入开销** | 同事务多一次任务表写入，存在可控写放大 | 对前台写入侵入最小，更适合极高吞吐写入负载 |
| **运维与重试** | 天然支持 `WHERE status = 'FAILED'` 按状态或业务条件查询与精准重试 | 通常仍需配套行级状态表，才能支撑精细故障排查与定向重算 |

#### 2. 隐藏状态机、读取语义权衡与分组原子发布
- **为何不能靠 `result IS NULL` 判完成？** 读出 `NULL` 可能对应三种完全不同的真实情况：还在排队/推理（`PENDING`）、重试耗尽终败（`FAILED`）、或模型合法返回空值（`READY`）。因此内核必须维护**隐藏状态列**显式区分三态。
- **默认读 vs 严格读（`strict_read`）的设计权衡**：
  - **默认读**：未就绪（`PENDING`）和失败（`FAILED`）行返回 `NULL`，保证外部模型抖动不阻塞主业务读取；
  - **严格读（如 `SET SESSION ai_column_strict_read = ON`）**：只要语句引用的 AI 列中存在未就绪行就直接报错（仅访问普通列或其他全部就绪的 AI 列不受影响）。
  - **为什么严格读往往做成“列级检查”而非“行级检查”？** 若按行级检查，当查询计划或 `WHERE` 条件变化时，是否报错会随扫描范围漂移，在并发写期间很难定义清晰的隔离语义；采用列级检查可以给出稳定、与执行计划无关的一致性契约，明确以“并发写期间牺牲部分读可用性”换取“绝不静默读到残缺 AI 列”。
- **同行多 AI 列分组原子发布**：一行同时派生 `tags_ai` 和 `mm_emb` 时，两者推理耗时不同、甚至一个成功一个失败。内核应等同次变更的这组 AI 列全部进入终态（成功标 `READY`，终败标 `FAILED`）后，以**单个事务原子发布**，杜绝读者看到“新标签配旧向量”的撕裂行。

#### 3. 事务回滚与更新失效窗口（严防旧向量脏召回）
- **事务回滚**：基于同事务 Outbox（或严守仅消费 Committed Redo），主事务一旦 `ROLLBACK`，主表修改、状态标记、旧索引撤销与待执行任务**整体原子回滚**，绝不触发幽灵模型调用，也不残留脏向量。
- **更新失效窗口（极易忽视的线上坑）**：某行依赖列被 `UPDATE` 提交后、新向量还没算出的几百毫秒里，如果旧向量还留在向量索引里，用户搜旧语义就会把已经改头换面的记录误召回来！因此**必须在主表 `UPDATE` 同事务内同步置旧 AI 结果为 `NULL`、并将旧向量移出向量索引（或由 Delete Bitmap 即时屏蔽）**，等新向量安全回写后再重新入索引；若事务回滚，旧索引状态同步恢复。

#### 4. 并发领取、多维版本门控与乱序时序推演
多 Worker 并发推理时，先用**租约（Lease：`lease_owner` + `lease_expire_at`）**防止同一任务被重复领取（Worker 崩溃后租约超时自动回收），再在回写阶段基于**当前读 + 行锁**执行**四维版本门控 CAS**：① 目标行未删除；② `request_id` 与当前待回写请求匹配；③ Schema 列定义版本 `def_version` 未变更；④ `lease_owner` 仍有效。

下面用一张 5 步并发时间线，直观演示它如何同时挡住**乱序覆盖、删行复活、并发 DDL**，并放行**合法手动重试**：

| 时刻 | 发生事件 | 行内当前元状态（`req_id / def_ver / 状态`） | 回写门控判定与结果 |
| :--- | :--- | :--- | :--- |
| **T1** | 业务改正文 V1 提交，派发 Task1（模型抖动耗时 300ms） | `req=101 / def=1 / PENDING` | Task1 领取租约 L1，正在推理 |
| **T2** | 业务再次改正文 V2 提交，旧索引失效，派发 Task2（耗时 80ms） | `req=102 / def=1 / PENDING` | Task2 领取租约 L2；`req_id` 推进到 102 |
| **T3** | **Task2 先返回**，持当前读行锁校验 `(存在, req=102, def=1, L2)` | `req=102 / def=1 / READY` | **校验通过**：原子落盘 V2 结果并入向量索引 |
| **T4** | **迟到的 Task1 返回**，试图写回 `(req=101, def=1, L1)` | `req=102 / def=1 / READY` | **校验失败（`101 ≠ 102`）**：静默丢弃并 ACK，V2 毫发无损 |
| **T5** | 运维手动重试（分配 `req=103`）或执行 `ALTER MODIFY`（`def=2`） | `req=103` 或 `def=2` | 手动重试凭新 `req=103` 合法覆盖；跨 DDL 的旧 `def=1` 任务全部被拦截 |

> 相比早期容易想到的简单条件 `src_version == task.version && ai_applied_version < task.version`，引入独立的 `request_id` 与 `def_version` 刚好补齐了两个致命死角：**源列未变时的合法手动重试**，以及**推理中途改列定义/换维度**。

#### 5. 删除重建与模型/维度在线演进
- **行删除清理**：`DELETE` 主表行时同事务清理待办任务，向向量索引写入逻辑墓碑（Tombstone）与 Delete Bitmap 立即屏蔽召回；后台 Compaction 物理回收图节点并修补邻接边，防止 HNSW 图删成“孤岛”。
- **模型升级 / 调整 MRL 维度**：新旧向量不在同一几何空间，绝不能原地覆盖。工程上采用**影子双轨重建**：建绑定新 `EmbeddingProfile` 的影子列与影子索引 → 基于一致性 MVCC 快照全量 Backfill → 追平回填期间的增量变更 → 元数据层原子切换列/索引指针 → 异步回收旧对象。

#### 6. 故障恢复与外部模型异常分层兜底
- **节点崩溃恢复（与 ARIES 闭环）**：重启后先由 WAL 完成 `Analysis → Redo → Undo`，把主表、隐藏状态列和持久化任务表拉回严格的提交一致态；恢复扫描线程随后从最近安全 Checkpoint 捞出所有 `PENDING` 或租约过期的任务重新投递。**At-Least-Once 调度投递 + 多维版本门控幂等写回 = 最终状态的精确收敛**。
- **外部模型故障的分层治理**：
  - **限流与有限重试**：按模型 Endpoint 实施并发上限与指数退避重试（应对超时、HTTP 429、5xx、连接中断）；耗尽 `max_retries` 后仅把对应列标为 `FAILED`，支持运维按状态或业务谓词定向重试（如 `ALTER TABLE products RETRY AI COLUMN tags_ai WHERE status = 'FAILED'`）。
  - **区分“写回幂等”与“上游已算完但响应丢包”**：若模型服务端实际已推理扣费但回包在网络超时丢失，Worker 重试会引发真实的二次上游调用。版本门控能守住库内结果绝对正确，却省不回丢包多花的 Token 费用——因此内核必须观测实际调用次数并合理设置超时与退避，避免过短超时引爆重试风暴。
  - **查询侧优雅降级**：当外部 Embedding 服务长时间故障、新写入行暂缺向量时，混合检索可自动降级为**全文倒排（BM25）+ 标量过滤**保底，避免单点模型不可用拖死全库查询。

---

## 四、小结

拆解完存储持久化、向量检索与异步 AI 列，最核心的一条工程直觉逐渐清晰：

- **存储与事务层**靠 LSM-Tree、MVCC 和 WAL/ARIES 把高频并发写入锚定在确定的提交顺序上；
- **向量检索层**靠量化精排、过滤感知遍历、RRF 融合和异步双层图索引，在单机内存墙、低选择率过滤与流式 P99 间做好权衡；
- **异步 AI 列层**则靠同事务失效、隐藏状态机、租约并发、多维版本门控与检查点重放，把最不稳定的外部模型推理收编进了确定性的数据库状态机里。

> **AI 派生列最难的从来不是调通一次模型接口，而是用数据库的提交边界、状态机、多维版本校验与检查点重放，让不可控的外部推理收敛成可靠的数据底座。**

---

## 五、参考资料与延伸阅读

### 数据库内核与存储
- [oceanbase/seekdb](https://github.com/oceanbase/seekdb) — AI 原生多模搜索数据库，LSM-Tree + 同步/异步双层向量索引 + 数据库内 AI + COW 沙箱
- [postgres/postgres](https://github.com/postgres/postgres) — 页式 B+Tree 与经典 MVCC / WAL 实现对照
- [Architecture of a Database System (Hellerstein et al., 2007)](https://db.cs.berkeley.edu/papers/fntdb07-architecture.pdf) — 关系数据库五大核心组件全景综述
- [ARIES: A Transaction Recovery Method (Mohan et al., 1992)](https://web.stanford.edu/class/cs345d-01/rl/aries.pdf) — WAL、Fuzzy Checkpoint 与三阶段崩溃恢复经典论文
- [The Log-Structured Merge-Tree (O'Neil et al., 1996)](https://www.cs.umb.edu/~poneil/lsmtree.pdf) — OceanBase / seekdb 底层 LSM-Tree 存储理论原点

### 向量检索与索引算法
- [antgroup/vsag](https://github.com/antgroup/vsag) — seekdb 默认向量检索底座（图索引、稀疏检索与 RaBitQ 量化）
- [milvus-io/milvus](https://github.com/milvus-io/milvus) & [Milvus SIGMOD 2021](https://www.cs.purdue.edu/homes/csjgwang/pubs/SIGMOD21_Milvus.pdf) — 云原生分布式向量库与 Cache 优化
- [qdrant/qdrant](https://github.com/qdrant/qdrant) — Rust 向量引擎，Payload 过滤与量化压缩工程实践
- [pgvector/pgvector](https://github.com/pgvector/pgvector) — PostgreSQL 向量扩展与 Iterative Index Scan
- [facebookresearch/faiss](https://github.com/facebookresearch/faiss) & [Billion-scale similarity search with GPUs](https://arxiv.org/abs/1702.08734) — GPU 批量检索基准
- [Survey of Vector Database Management Systems (Pan et al., VLDBJ 2024)](https://dbgroup.cs.tsinghua.edu.cn/ligl/papers/vldbj2024-vectordb.pdf) — 向量数据库系统级全景综述
- 核心索引与过滤论文：[HNSW (2016)](https://arxiv.org/abs/1603.09320) · [DiskANN (NeurIPS 2019)](https://papers.nips.cc/paper/9527-rand-nsg-fast-accurate-billion-point-nearest-neighbor-search-on-a-single-node) · [ACORN (SIGMOD 2024)](https://arxiv.org/abs/2403.04871)

### 多模态表征、RAG 与 AI 派生列
- [openai/CLIP](https://github.com/openai/CLIP) & [Learning Transferable Visual Models (2021)](https://arxiv.org/pdf/2103.00020) — 双塔图文对比学习奠基作
- [Qwen3-VL](https://github.com/QwenLM/Qwen3-VL)（[技术报告](https://arxiv.org/abs/2511.21631)）与 [Qwen3-VL-Embedding](https://github.com/QwenLM/Qwen3-VL-Embedding)（[论文](https://arxiv.org/abs/2601.04720)） — 统一多模态表征与重排框架
- [pixeltable/pixeltable](https://github.com/pixeltable/pixeltable) — 声明式多模态计算列与增量维护参考实现
- [infiniflow/ragflow](https://github.com/infiniflow/ragflow) & [oceanbase/powercontext](https://github.com/oceanbase/powercontext) — 深度文档解析 RAG 与可溯源 Agent 记忆实践
- 多模态检索核心文献：[RAG (2020)](https://arxiv.org/abs/2005.11401) · [MRL (NeurIPS 2022)](https://arxiv.org/abs/2205.13147) · [ColPali (2024)](https://arxiv.org/abs/2407.01449) · [VisRAG (2024)](https://arxiv.org/abs/2410.10594)
