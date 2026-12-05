# `pgbreaker` 极简内核架构设计文档（v2.0 克制版）

> **一句话定位**：*A minimal, lock-free Circuit Breaker & SQL Concurrency/QPS Limiter inside PostgreSQL.*  
> **核心哲学**：**内核态只做只有内核能做的最小止损原语；一切业务语义、策略编排与集群治理全部留给上层。**  
> **前置调研**：[pg-circuit-breaker-market-and-tech-research.md](../research/pg-circuit-breaker-market-and-tech-research.md)

---

## 1. 设计边界与克制原则（Goals & Non-Goals）

做好一个进生产核心库的 PG 插件，**决定成败的不是加了多少功能，而是砍掉了多少不该放进内核的逻辑**。

### 1.1 我们只做这 3 件“只有 PG 内核能做到极致”的事

1. **v0.1 · 精确 SQL 并发控制与熔断（CCL / Trip）**：按 `(query_id, db_oid, role_oid)` 三元整数键限制活跃并发数（设为 `0` 即一键微秒级熔断），天然覆盖 Simple 与 Extended Query Protocol（含缓存 `PREPARE/EXECUTE`）。
2. **v0.1 · 精确平滑 QPS 限流（GCRA）**：基于单 64-bit 原子变量的无锁令牌桶，拦截突发高频查询洪峰。
3. **v0.2 · 节点硬过载自动泄流（Adaptive Circuit Breaker）**：当节点活跃并发或锁等待队列突破硬水位时，进入 `CLOSED → OPEN → HALF_OPEN` 状态机，自动快速拒绝新建普通查询，优先保住已持有写事务 XID 的在途会话与管理员逃生通道。

### 1.2 明确不做的事（Non-Goals / 设计红线）

以下能力全部属于**上层业务态、代理层或外部管控平台职责**，**严禁**塞入 `pgbreaker` 内核热路径：

| 明确不做 | 归属层级 / 替代方案 | 不放进内核的原因 |
| :--- | :--- | :--- |
| **SQL 审核 / 防注入 / 无 `WHERE` 拦截 / 危险 DDL 防护** | `pg-safeupdate`、`pg_savior`、Bytebase、SQL 审核网关 | 属于语义/安全治理，与过载止损正交，避免走上阿里云 `sql_firewall` 因复杂解析崩库废弃的老路 |
| **按 `application_name` / 正则 / 表名 / SQL 文本的业务规则引擎** | 代理层（ProxySQL / PgDog）或业务网关 | 热路径做字符串匹配或 AST 遍历会拖慢所有查询且易踩坑；`application_name` 可由客户端随意伪造 |
| **业务优先级打分 / 多租户配额 / TTL 定时调度 / 规则自动推荐** | 外部管控面 / DBA 脚本 / `pg_cron` | 属于策略编排层逻辑，外部调用 `pgbreaker.set_rule / remove_rule` 即可实现，无需污染内核 |
| **跨节点规则同步（主备 WAL 同步 / 分布式一致）** | 上层运维编排（Ansible / Patroni / 管控平台） | 主库与只读备库流量形态截然不同；规则**严格节点本地生效**，反而让只读备库也能直接执行紧急熔断，且防止误操作通过复制扩散到全集群（同 AliSQL CCL 最佳实践） |
| **PG 进程内等待队列（Wait Queue）** | 连接池（PgBouncer / Odyssey） | PG 多进程模型下排队会持续霸占 OS 进程、`max_connections` 并钉死事务 `xmin` 拖垮 `VACUUM`；内核态只做确定性 **Fast-Fail** |
| **连接风暴防护** | PgBouncer / Odyssey | 插件在 `fork()` + 认证后才执行，无法替代连接池 |
| **静态估算代价拦截（`max_cost`）** | `pg_plan_filter`（已有成熟开源插件） | 避免功能重叠与统计信息过期带来的误杀争议，聚焦实时并发与过载保护 |

---

## 2. ADR-001：核心实现语言选型（纯 C PGXS vs Rust `pgrx`）

因为砍掉了全部上层业务逻辑，整个 `pgbreaker` v0.1 代码体量可压在 **~1,500 行以内**，85% 都是贴着 PG 内核跑的 Hook、共享内存与原子原语：

| 维度 | 纯 C（C99 + PGXS / Meson） | Rust（`pgrx`） |
| :--- | :--- | :--- |
| **与极简内核插件的契合度** | **极高**：无外部重型算法库，直接对齐 `contrib/pg_stat_statements` 风格，零 `malloc` 固定共享内存，15 分钟即可全量代码审计 | 偏重：大部分代码仍在 `unsafe { pg_sys::... }` 裸指针中操作 Hook 与 Shmem，还要维护 `#[pg_guard]` 与 `siglongjmp`/`Drop` 边界 |
| **社区分发与打包阻力** | **最低**：零运行时依赖，`make && make install` 秒级编译，最易进入 **PGDG / Pigsty / CloudNativePG / 企业离线内网** | 需绑定特定 Rust toolchain + `cargo-pgrx` + LLVM/libclang，跟进 PG 新大版本受制于上游 `pgrx` 节奏 |
| **安全保障方式** | 核心无 PG 依赖的 `src/core/` 跑 **ASan + UBSan + TSan + 64 线程压测 + Fuzzing**；极简代码本身就是最好的安全防线 | 纯 Rust 逻辑天然内存安全，`panic!` 可安全转为事务 `ERROR` |

- **默认推荐**：**纯 C（C99 + PGXS）**。
- **例外**：若核心维护者主力为 Rust 且不熟悉 C 生产开发，则选 Rust，但务必遵守下文相同的“核心引擎与 PG Hook 适配层彻底解耦”接缝设计，严禁把复杂逻辑塞进 `unsafe` Hook 层。

---

## 3. 极简架构与深模块拆分（v0.1 零 Background Worker！）

### 3.1 关键架构瘦身：为什么 v0.1 不需要 Background Worker 与系统表？

对照初版设计，本版做了一个核心减法：**v0.1 移除 Background Worker、移除 SPI、移除持久化系统表**，改用类似 `pg_stat_statements` 的**节点本地原子状态文件（`$PGDATA/pg_stat/pgbreaker.rules`）**：

- **写入规则时**：`set_rule()` / `remove_rule()` 在短写锁保护下更新共享内存规则表、递增 `rule_epoch`，并原子落盘（`write tmp → fsync → rename`）。
- **重启 / 崩溃恢复时**：`shmem_startup_hook` 在 Postmaster 接受任何客户端连接之前直接加载本地状态文件恢复全部规则——**无需后台进程，彻底解决阿里云/腾讯云/华为云 PG CCL 重启丢规则的痛点！**
- **只读备库直接可用**：传统系统表方案在只读备库上无法 `INSERT/UPDATE` 规则表；本设计在**只读备库上可直接执行 `SELECT pgbreaker.trip(query_id)` 紧急止血**！
- **无单库绑定**：不依赖 `pgbreaker.database = 'postgres'` 这种配置陷阱，连接任意数据库调用规则函数均操作同一份实例级共享内存。

### 3.2 极简数据流架构

```mermaid
flowchart LR
    subgraph HotPath["数据面 Hot Path (每个 PG Backend, 零锁)"]
        Hook["PgHookAdapter<br/>ExecutorStart / ExecutorEnd<br/>XactCallback / ShmemExit"]
        Cache["Backend 本地只读缓存<br/>(比对 rule_epoch 按需刷新)"]
        Core["Core Engine (零 postgres.h)<br/>O(1) 整数键匹配 + 原子并发/GCRA"]
        Ledger["BackendSlotLedger<br/>(嵌套栈 + 异常/退出必归还)"]
    end

    subgraph Shmem["固定预分配共享内存 (< 1 MB)"]
        Hdr["ShmemHeader<br/>(rule_epoch, rule_count, write_lock)"]
        Slots["RuleSlot[MAX_RULES]<br/>(整数键 + atomic active_cnt + atomic gcra_tat)"]
    end

    subgraph Persist["本地原子持久化 (无 BgWorker / 无 SPI)"]
        SQL["SQL Control API<br/>set_rule / trip / remove_rule"]
        File[("$PGDATA/pg_stat/pgbreaker.rules<br/>write-tmp + fsync + rename")]
    end

    Hook --> Core
    Core --> Cache
    Cache -. "epoch 变更时同步" .-> Slots
    Core -- "纯 atomic CAS" --> Slots
    Core --> Ledger

    SQL -- "短 write_lock 更新" --> Hdr
    SQL --> Slots
    SQL -- "原子落盘" --> File
    File -. "shmem_startup_hook 启动加载" .-> Slots
```

### 3.3 四个极简深模块（Deep Modules）

| 模块 | 职责与代码路径 | 对外 Interface | 为什么这样切缝（Seam） |
| :--- | :--- | :--- | :--- |
| **`pgb_core`** | `src/core/`（**零 `postgres.h` 依赖**）<br/>规则匹配、无锁并发 CAS、无锁 GCRA QPS、槽位嵌套账本 | `pgb_match(snap, key) -> idx`<br/>`pgb_try_acquire(slot, now_ns) -> rc`<br/>`pgb_release(slot, gen)`<br/>`pgb_ledger_push/pop/drain()` | 可在宿主机脱离 PG 独立编译，直接跑 **ASan / UBSan / TSan + 64 线程并发压测 + 模糊测试** |
| **`pgb_shmem`** | `src/pg/shmem.c`<br/>固定共享内存初始化、本地快照刷新、本地状态文件原子读写 | `pgb_shmem_request()`<br/>`pgb_shmem_startup()`<br/>`pgb_snapshot_refresh()`<br/>`pgb_persist_save/load()` | 隔离 PG 共享内存与文件 I/O 细节；保证热路径永远只读快照 + 原子操作 |
| **`pgb_hooks`** | `src/pg/hooks.c`<br/>挂载 `ExecutorStart/End`、`RegisterXactCallback`、`RegisterSubXactCallback`、`before_shmem_exit` | `_PG_init()` | 极薄胶水层：只负责读取 `(queryId, MyDatabaseId, GetUserId())`、豁免检查、调用 `pgb_core`、抛 `ereport` |
| **`pgb_api`** | `src/pg/api.c`<br/>暴露极简 SQL 控制函数与实时状态视图 | 5 个 SQL 函数 + 2 个视图 | 控制面全部收敛于此，写操作统一走短 `LWLock` + 递增 `rule_epoch` + 原子落盘 |

---

## 4. 共享内存数据结构与热路径开销分析

### 4.1 极简规则槽位（零字符串、固定布局、防伪共享）

```c
/* 规则匹配键：纯整数，16 字节，0 / InvalidOid 代表通配 */
typedef struct PgbRuleKey
{
    int64  query_id;   /* 来自 PG 核心 compute_query_id (0=通配) */
    Oid    db_oid;     /* MyDatabaseId (0=通配) */
    Oid    role_oid;   /* GetUserId()  (0=通配) */
} PgbRuleKey;

/* 单条规则槽位：元信息与高频原子写分处独立 cacheline */
typedef struct PgbRuleSlot
{
    /* --- 只读区 (仅控制面写，改完递增 rule_epoch) --- */
    uint32           rule_id;
    uint64           rule_gen;        /* 槽位代际号，防槽位复用时旧会话误释放 */
    PgbRuleKey       key;
    int32            max_concurrency; /* -1=不限, 0=立即熔断, >0=最大并发 */
    int32            max_qps;         /* -1=不限, >0=最大 QPS */
    int32            burst;           /* GCRA 突发容忍度 (默认 max(1, max_qps/10)) */
    bool             shadow;          /* true=仅计数不拦截 */
    bool             in_use;

    /* --- 独立 cacheline 热态原子区 (热路径无锁 CAS) --- */
    pg_atomic_uint32 active_count;    /* 当前并发占用数 */
    pg_atomic_uint64 gcra_tat_ns;     /* GCRA 理论到达时间 (仅 max_qps > 0 时使用) */
    pg_atomic_uint64 hits_total;      /* 累计命中 */
    pg_atomic_uint64 rejects_total;   /* 累计拦截 (ENFORCE) */
    pg_atomic_uint64 shadows_total;   /* 累计影子命中 (SHADOW) */
} PgbRuleSlot;
```

### 4.2 确定性匹配优先级（无“打分引擎”，最多 4 次 O(1) 探测）

热路径在进程本地哈希表中按固定精确度顺序做最多 4 次纯整数 O(1) 查找（若某维度全局未配置规则，通过 `present_mask` 位图直接跳过该次探测！）：

1. `(query_id, db_oid, role_oid)` — 最精确
2. `(query_id, db_oid, 0)` 或 `(query_id, 0, role_oid)`
3. `(query_id, 0, 0)` — 最常用的全局 `query_id` 熔断/限流
4. `(0, db_oid, role_oid)` / `(0, db_oid, 0)` / `(0, 0, role_oid)` / `(0, 0, 0)` — 库/角色/实例兜底

> **零系统调用极致优化**：
> - 未配置任何规则时（`rule_count == 0`）：1 次原子读即直接返回，开销 **< 5ns**。
> - 仅配置 `max_concurrency`（`max_qps == -1`）时：**不调用任何时钟函数**，仅 1 次本地哈希查找 + 1 次原子 CAS。
> - 配置了 `max_qps > 0` 时：才读取单调时钟 `clock_gettime(CLOCK_MONOTONIC)` 执行单 64-bit GCRA CAS。

---

## 5. 内核安全铁律（5 条绝对不变量）

1. **绝不自锁**：默认硬豁免 `superuser()`、`pg_use_reserved_connections` 成员及系统后台进程；任意时刻 `ALTER SYSTEM SET pgbreaker.enabled = off` + `SELECT pg_reload_conf()`（`SIGHUP`）立即热旁路，无需重启。
2. **绝不泄漏槽位**：在 `ExecutorStart_hook` 申请的每一个并发槽位，同时登记在进程内固定深度栈 `BackendSlotLedger`（32 层）中，绑定三重释放出口：
   - 正常结束：`ExecutorEnd_hook` 释放；
   - 报错 / 超时 / `pg_cancel_backend` / 子事务回滚（`siglongjmp` 跳过 `ExecutorEnd_hook`）：`RegisterXactCallback` + `RegisterSubXactCallback` 兜底释放；
   - 进程异常终止：`before_shmem_exit` 全部清零释放（归还前比对 `rule_gen` + 饱和减法防下溢）。
3. **绝不递归自锁 & 重复计数**：
   - `IsParallelWorker()` 并行子进程一律跳过，避免 1 条查询扣 N 个槽位；
   - 追踪 `nesting_level`，默认仅拦截顶层语句（避免触发器/PLpgSQL 内层调用把 `max_concurrency=1` 的自身锁死）。
4. **绝不因插件故障影响可用性（Fail-Open）**：状态文件损坏或版本不兼容时记 `WARNING` 日志并空规则启动，**绝不阻塞 PG 启动**；拒绝日志内置采样限频，绝不打爆磁盘。
5. **绝不模糊报错**：被熔断时返回明确错误码与上下文（如 `ERRCODE_TOO_MANY_CONNECTIONS` / 自定义清晰 `SQLSTATE` + `DETAIL: pgbreaker rule_id=..., reason=concurrency_limit|qps_limit`），便于客户端连接池识别并执行指数退避。

---

## 6. 极简 SQL 接口与 GUC（整套表面仅 4 GUC + 5 函数 + 2 视图）

### 6.1 GUC 参数（仅 4 个）

| GUC | 默认值 | 生效级别 | 作用 |
| :--- | :--- | :--- | :--- |
| `pgbreaker.enabled` | `on` | `PGC_SIGHUP` | 全局热旁路总开关 |
| `pgbreaker.shadow` | `off` | `PGC_SIGHUP` | 全局影子开关（`on` 时所有规则仅计数不拦截） |
| `pgbreaker.max_rules` | `1024` | `PGC_POSTMASTER` | 共享内存最大规则槽位数（16–16384） |
| `pgbreaker.log_rejects` | `off` | `PGC_SIGHUP` | 是否限频输出拒绝日志（最多每秒 N 条） |

### 6.2 SQL 函数与视图（极简幂等）

```sql
-- 1. 救火 1 秒快捷键：立刻熔断某个 query_id
SELECT pgbreaker.trip(query_id => -4829103847129384);

-- 2. 通用幂等写入/更新规则（Upsert on (query_id, db_name, role_name)）
SELECT pgbreaker.set_rule(
    query_id        => 771829301293847,  -- 默认 0 (通配)
    db_name         => NULL,             -- 默认 NULL (通配)
    role_name       => NULL,             -- 默认 NULL (通配)
    max_concurrency => 20,               -- -1 不限, 0 熔断, >0 上限
    max_qps         => 500,              -- -1 不限, >0 QPS 上限
    burst           => 50,               -- 可选突发容忍
    shadow          => false             -- 可先 true 观察再切 false
);

-- 3. 删除 / 清空 / 重置统计
SELECT pgbreaker.remove_rule(rule_id => 1);
SELECT pgbreaker.clear_rules();
SELECT pgbreaker.reset_stats();

-- 4. 仅 2 个观测视图（天然对接 Prometheus postgres_exporter）
SELECT * FROM pgbreaker.rules;   -- 规则定义 + 实时 active_count / hits / rejects / shadows
SELECT * FROM pgbreaker.status;  -- enabled, shadow, rule_epoch, rule_count, max_rules, persist_path
```

---

## 7. 演进路线图（严守克制边界）

### v0.1（MVP · 聚焦核心、做到生产级极致）
- 交付上述全部 **4 GUC + 5 函数 + 2 视图**，纯共享内存 + 本地原子文件持久化（零 Background Worker、支持主库与只读备库、重启自动恢复）。
- 覆盖 PG 14–18 CI 测试矩阵：
  - `src/core/` 宿主机 ASan + UBSan + TSan + 64 线程并发测试；
  - Perl TAP 混沌测试（报错 / 超时 / `pg_cancel_backend` / `pg_terminate_backend` / `SAVEPOINT` 回滚 / PLpgSQL 递归 / Extended Query Protocol / 重启恢复 / 只读备库紧急熔断，断言 `active_count == 0` 零泄漏）；
  - 公开 `pgbench` 压测报告（证明热路径额外开销 **< 1%**）与 30 秒 `docker compose` 对比 Demo。

### v0.2（仅叠加 1 个硬核内核原语：显式 Opt-in 的自适应泄流）
- 吸取云厂商不敢推“黑盒自动杀 SQL”的教训，v0.2 的自适应过载状态机（`CLOSED → OPEN → HALF_OPEN`）严格遵循 **显式 Opt-in、绝不黑盒误杀核心交易** 原则：
  - 仅在管理员明确启用、且明确指定“允许被过载泄流的非核心 `role_oid` / 只读查询”时生效（默认 `shadow` 观察模式）；
  - 仅读取 PG 内核原生硬指标（`ProcArray` 活跃会话数 + 锁等待数）；
  - **Lock-Aware 保护**：对已持有写事务 XID 的会话与管理员角色绝对放行以加速提交释锁；压力回落后经 `HALF_OPEN` 比例探活自动恢复。
- **仍不引入**黑盒自动拦截核心写 SQL、复杂业务策略、SQL 审核、跨节点同步或管控台——把这些留给愿意围绕 `pgbreaker` 建生态的上层工具。

### v1.0（社区分发标准化）
- 适配 PG 19；上架 **PGXN**、提交 **Pigsty** 与 **CloudNativePG OCI Image Volume** 扩展包，采用 **PostgreSQL License**（或 **Apache-2.0**）彻底消除企业集成顾虑。
