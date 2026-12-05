# PostgreSQL 熔断止损插件（pgbreaker）行业调研与产品可行性报告

> **调研日期**：2026-12-05  
> **调研方法**：所有产品能力、插件现状与技术细节均核验自**一手来源**（PostgreSQL 16–19 官方文档与源码树、GitHub 仓库与真实源码、PGXN、云厂商官方文档、大厂数据库稳定性工程博客）。

---

## 执行摘要（Executive Summary）

### 一句话结论

1. **开源社区空白是真的**：截至 2026 年底，在原生开源 PostgreSQL（Vanilla PG）生态中，**不存在**成熟、生产级、被广泛采用的 **SQL 级并发控制（CCL）、QPS 限流或自适应过载熔断插件**。
2. **商业需求也是被强验证的**：国内三大云厂商（阿里云 RDS PG `rds_ccl` / PolarDB PG、腾讯云 `tencentdb_sql_throttling`、华为云 RDS PG `rds_pg_sql_ccl` / GaussDB）全部针对 PG 自研了闭源 SQL 限流方案，且在开源版中刻意未开放；同时阿里云 DAS、腾讯云 DBbrain、华为云 DAS 的**“自动/自治限流”至今几乎仍是 MySQL 专属**，海外云厂商（AWS/GCP/Azure）更是全面空白。
3. **但“独立做成商业化纯 PG C 插件”胜率极低，必须选对形态和切入点**：
   - **❌ 不建议做**：纯闭源商业化 PG 内核 C 插件（公有云 RDS/Aurora/Cloud SQL 全部封杀自定义 `shared_preload_libraries` 插件，直接切掉 70%+ 商业市场；且内核态崩溃半径极大，DBA 对年轻第三方闭源 C 插件天然不信任）。
   - **✅ 值得做的三条高胜率路径**：
     1. **开源社区标杆插件（技术影响力 / 自建 PG 刚需卡位）**：填补社区空白，面向 K8s（CloudNativePG）、Patroni、Pigsty、金融政企私有化等自建 PG 群体，做轻量、安全、零崩库的开源 `pg_ccl` + 自适应熔断 + Plan 隔离插件。
     2. **如果目标是商业创业：做“Proxy-first + 插件增强”的数据库流量治理网关**：通过代理层（兼容托管云 RDS/Aurora）统一解决连接风暴 + SQL 级限流/熔断/热点读合并，把 PG 插件作为自建客户的可选内核增强探针。
     3. **如果是企业内部自建 PG 稳定性基建**：**极高 ROI**，强烈值得做，但必须纳入“连接池 + PG 插件 + 外部 Watchdog + 应用退避”的四层纵深防御体系中，切忌指望插件单点包打天下。

---

## 一、业界现状全景调研

### 1.1 PostgreSQL 原生能力现状（PG 16 – PG 19）

PostgreSQL 核心团队长期坚持“调度/准入交给外部连接池与 OS”的设计哲学，截至 **PostgreSQL 19**，内核原生仍**没有任何**资源组、SQL 并发控制（CCL）、QPS 限流、自适应过载熔断或全局内存硬上限能力。

| 原生能力 | 引入/更新版本 | 作用机制 | 面对异常业务流量的核心局限 | 一手来源 |
| :--- | :--- | :--- | :--- | :--- |
| `statement_timeout` / `lock_timeout` | 核心内置 | 单条 SQL 执行或等锁超时后中止 | **纯事后被动止损**：突发千级并发慢 SQL 时，每次请求都必须先吃满超时时间，CPU/IO 已被打爆 | [PG Runtime Config Client](https://www.postgresql.org/docs/current/runtime-config-client.html) |
| `idle_in_transaction_session_timeout` / `idle_session_timeout` | PG 9.6 / PG 14 | 清理空闲长事务或空闲连接 | 只治空闲泄漏，不治活跃流量洪峰 | [PG Runtime Config Client](https://www.postgresql.org/docs/current/runtime-config-client.html) |
| `transaction_timeout` | **PG 17** | 限制单个事务总生命周期（含活跃+等待） | 防止多语句慢滴事务长期持锁，但无法限制高并发短查询风暴 | [PG 17 Release Notes](https://www.postgresql.org/docs/17/release-17.html) |
| `reserved_connections` | **PG 16** | 为非 superuser 监控/运维角色预留连接槽位 | 仅保证满连接时 DBA 能连上去救火，不能对业务流量削峰或分级降级 | [PG 16 Release Notes](https://www.postgresql.org/docs/16/release-16.html) |
| `max_connections` / Role `CONNECTION LIMIT` | 核心内置 | 全局、角色或库级静态连接上限 | 经过 PgBouncer 事务池共享同一业务账号后完全失效；无法区分 SQL 维度 | [PG ALTER ROLE](https://www.postgresql.org/docs/19/sql-alterrole.html) |
| `temp_file_limit` / `work_mem` | 核心内置 | 单会话临时文件上限 / 单算子内存预算 | `work_mem` 按算子 × 并行度 × 并发会话相乘，**无全局内存防 OOM 硬上限** | [PG Runtime Config Resource](https://www.postgresql.org/docs/current/runtime-config-resource.html) |
| `pg_plan_advice` / `pg_stash_advice` | **PG 19** | 按全局或 `query_id` 固定执行计划 | 仅防计划退化，不具备拦截、限流或排队能力 | [PG 19 `pg_plan_advice`](https://www.postgresql.org/docs/19/pgplanadvice.html) |

> **社区核心动态**：`pgsql-hackers` 上关于 Admission Control（2009）、全局内存硬顶 `max_total_backend_memory`（2022–2023）的提案均未合入核心；2025–2026 年的 [`query_work_mem` 提案](https://www.postgresql.org/message-id/179106756531.274884.9866634099979671297@gmail.com) 也仍聚焦单查询内存分配而非过载熔断。**短期内（3–5 年）不要指望 PG 原生内置 SQL 熔断限流。**

---

### 1.2 开源 PostgreSQL 插件生态审计（Vanilla PG）

经核查 GitHub 仓库源码与 PGXN，原生开源 PG 插件在**止损/流控/熔断**维度呈现明显的“**窄点有成熟工具，核心流控完全真空**”格局：

| 插件名称与源码 | Stars / 状态 | 语言 & PG 版本 | 核心机制（源码级核验） | 核心缺陷 / 为何不能解决你的问题 |
| :--- | :--- | :--- | :--- | :--- |
| [**`pg_plan_filter`**](https://github.com/pgexperts/pg_plan_filter) | 100★ · 活跃（2026-07 更新） | C · PG 14–18 | `planner_hook` + `ExecutorStart_hook` 拦截估算 `total_cost` 超限的语句或事务 | **只看估算代价**：统计信息过期易误杀/漏杀；无并发/QPS 限流、无 `queryid` 规则、无负载感知；`EXPLAIN` 也会被拦 |
| [**`pg-safeupdate`**](https://github.com/eradman/pg-safeupdate) / [**`pg_savior`**](https://github.com/viggy28/pg_savior) / [**`pg_strict`**](https://github.com/spa5k/pg_strict) | 154★ / 100★ / 20★ · 活跃 | C / Rust(pgrx) · PG 14–19 | `post_parse_analyze_hook` / `ProcessUtility_hook` 拦截无 `WHERE` 的 `UPDATE`/`DELETE` 或高危 DDL | **纯防人为误操作护栏**，与业务异常流量熔断、限流无关 |
| [**`PG-Circuit/pg-circuit`**](https://github.com/PG-Circuit/pg-circuit) | 14★ · 2026-09 新出（Open-Core） | C + Go · PG 16–18 | 挂钩 planner/utility/executor，做危险操作分类与风险打分 | **社区版严重阉割**：源码 `policy_stub.c` 与 `circuit_breaker.c` 显示自定义策略与自适应压力模式仅付费版可用；且 **所有 `SELECT` 和带 `WHERE` 的 DML 均被直接放行** |
| **`appstonia/pg_qos`**（原库已 **404**，仅存 0★ fork [`procyberian/pg_qos`](https://github.com/procyberian/pg_qos)） | 原 ~64★，现 404 · GPL-3.0 | C · PG 15–18 | 按 `(role, db)` 限制事务/语句类别并发、限制 `work_mem`、Linux `sched_setaffinity` 绑核 | **原仓库已消失**；源码每条 SQL 抢占单个全局独占 `LWLock` 并线性扫描全部 backend，高并发自成瓶颈；粒度仅到 `(role, db, CmdType)`，无法按 `queryid` 限流 |
| [**`peterrobert401/pg_workload`** (`pg_governor`)](https://github.com/peterrobert401/pg_workload) | 0★ · 2026-11 个人项目 | C · 仅 PG 15–17 | 基于 `ConditionVariableTimedSleep` 实现按 role 分组的并发准入队列 | 零社区采用；无 `queryid`/SQL 模板级限流、无 QPS/熔断；队列唤醒使用全局 `ConditionVariableBroadcast` 易惊群；编不过 PG 18 |
| [**`sql_firewall_rs`** (`bisoft-postgresql-toolkit`)](https://github.com/bisoftbilgi/bisoft-postgresql-toolkit) | 5★ · 活跃 · GPL-3.0 | Rust(`pgrx`) · PG 13–18 | 命令审批、正则拦截、固定时间窗口限流 | 仅按 `(role)` / `(role, cmd)` 粗粒度限流，共享状态使用**单一全局 `SpinLock`**；源码中仍残留 `DEBUG` 警告日志，未达生产标准 |
| [**`uptimejp/sql_firewall`**](https://github.com/uptimejp/sql_firewall) | 175★ · **已停更 11 年** | C · 仅 PG 9.4 | 基于 `pg_stat_statements` 的白名单防火墙 | 停更于 2015 年，无法在现代 PG 编译；防 SQL 注入导向而非流量熔断 |
| [**`cybertec-postgresql/pg_cgroups`**](https://github.com/cybertec-postgresql/pg_cgroups) | 35★ · **已归档** | C | 将 postmaster 放入 Linux cgroup v1 | 仅支持集群级和老旧 cgroup v1，无法按 SQL/角色隔离，已废弃 |
| `pg_stat_monitor` (595★) / `pg_stat_kcache` (279★) / `pg_wait_sampling` (181★) / `pgsentinel` (192★) | 活跃成熟 | C · PG 14–19 | 采集分桶耗时、OS CPU/IO、等待事件、ASH | **纯只读可观测插件**，不做任何流量拦截、限流或熔断 |

> **开源衍生分支对比（无法直接用于 Vanilla PG）**：
> - **openGauss**（[源码 `sql_limit_mgr.cpp`](https://github.com/opengauss-mirror/openGauss-server)）：完整实现了内核级 SQL 限流（`GS_SQL_LIMIT` 支持 `unique_sql_id` 与关键字并发限制 + 时间窗口）和资源池，但其已演变为基于 PG 9.2 深度分叉的 C++ 线程池架构，**无法移植回原生 PG**。
> - **Apache Cloudberry / Greenplum**（[Resource Groups 文档](https://cloudberry.apache.org/docs/main/admin_guide/workload_mgmt/resource_groups.html)）：实现了双平面资源组（Coordinator 并发事务队列 + Linux cgroups CPU 隔离），同样绑定 MPP 魔改内核。
> - **开源版 PolarDB for PostgreSQL**（[`polardb/PolarDB-for-PostgreSQL`](https://github.com/polardb/PolarDB-for-PostgreSQL)）：源码中仅包含基于后台进程轮询 `/proc/<pid>/statm` 的 OOM 内存收割插件 `polar_resource_manager`，**未开源商业版中的 `rds_ccl` 与 PolarProxy SQL 限流**。

---

### 1.3 云厂商与商业化产品调研（严格区分 MySQL 与 PostgreSQL）

这是最容易产生误判的区域——**很多文章把云厂商的 MySQL 自治限流错当成 PG 也有**。经逐一核验官方文档，真实情况如下：

#### A. 国内云厂商（PG 已有“手动挡”闭源插件，但“自动挡”仍几乎是 MySQL 专属）

| 厂商与产品 | 所属层级 | PG 确认支持的能力 | 关键缺失与官方文档暴露的痛点 | 一手来源 |
| :--- | :--- | :--- | :--- | :--- |
| **阿里云 RDS PG (`rds_ccl`)** | 闭源 AliPG 内核插件 | 基于 `compute_query_id` 按 SQL 模板/`query_id` 限制并发与排队上限（`max_concurrency=0` 即熔断；超出 `max_waiting` 直接 `ABORT` 回滚）；可指定主/只读节点 | ① **DAS 自动/自治限流不支持 RDS PG**（仅 MySQL/PolarDB MySQL）；② **重启或主备切换后内存规则清空失效**，需人工重载；③ 早期 `sql_firewall` 插件因崩溃稳定性问题已被**官方明文废弃下线** | [RDS PG `rds_ccl`](https://help.aliyun.com/zh/rds/apsaradb-rds-for-postgresql/use-the-rds-ccl-extension-to-perform-sql-throttling-on-an-apsaradb-rds-for-postgresql-instance), [DAS 引擎支持矩阵](https://help.aliyun.com/zh/das/product-overview/supported-database-engines-and-features), [`sql_firewall` 废弃公告](https://www.alibabacloud.com/help/en/rds/apsaradb-rds-for-postgresql/use-the-sql-firewall-extension) |
| **阿里云 PolarDB for PG** | 闭源 PolarProxy 代理层 | 按 Endpoint 配置**并发数限流**或**单连接 QPS 限流**；支持模板/全文匹配与 **Extended Query Protocol**；队列上限 0–1024 防 Proxy OOM；设 0 即紧急熔断 | 不接入 DAS 自动限流；仅适用于集群/自定义代理地址，直连主地址无效；**不开源** | [PolarDB PG SQL限流](https://help.aliyun.com/zh/polardb/polardb-for-postgresql/sql-throttling) |
| **腾讯云 TencentDB PG (`tencentdb_sql_throttling`)** | 闭源内核插件 | `shared_preload_libraries` 加载，按 `queryid`/SQL 文本设置主/备节点最大并发 | ① **DBbrain 自治限流、SQL 限流、热点更新保护功能矩阵均明确标明 PG 不支持（✗）**；② **不支持直接配置 Extended Query Protocol SQL**；③ 重启/HA 切换/大版本升级后规则从内存失效需人工重载 | [TencentDB PG SQL限流](https://cloud.tencent.com/document/product/409/111196), [DBbrain 功能矩阵](https://cloud.tencent.com/document/product/1130/49291) |
| **华为云 RDS PG (`rds_pg_sql_ccl`)** | 闭源内核插件 + 控制台 | 支持全局最大并发 SQL 数（`max_concurrent_sql`）+ 单 `query_id`/关键字并发限流 + 最长等待时间（`max_wait`），控制台支持 Top SQL 一键推荐规则并豁免系统账号 | ① **RDS 自治限流仅支持 MySQL/TaurusDB/MariaDB，不支持 RDS PG**；② `add_ccl_rule_by_query` 对 JDBC 绑定变量语句失效（须从 `pg_stat_statements` 人工查 `queryid`）；③ 实例重启后规则全部停用 | [华为 RDS PG `rds_pg_sql_ccl`](https://support.huaweicloud.com/intl/zh-cn/usermanual-rds-pg/rds_09_0073.html), [控制台 SQL 限流](https://support.huaweicloud.com/usermanual-rds-pg/rds_pg_08_0033.html) |
| **华为云 GaussDB（主备版） & GaussDB(DWS)** | 闭源商业内核（PG 衍生） | **业内最接近闭环熔断的 PG 衍生商业方案**：GaussDB 主备版支持 CPU+内存+活跃会话联合触发**自治限流**及**紧急通道（Emergency Channel，防过载锁死连不上库）**；GaussDB(DWS) 支持 `except_rule` 异常规则运行期查杀并将高频违规 `unique_sql_id` **自动拉入 `CREATE BLOCK RULE` 熔断黑名单** | 强绑定华为商用数据库引擎与底座，无法用于社区 PG | [GaussDB SQL 限流与自治限流](https://support.huaweicloud.com/usermanual-gaussdb/gaussdb_01_462.html), [DWS 异常规则](https://support.huaweicloud.com/intl/zh-cn/mgtg-dws/dws_01_72367.html), [DWS 查询拦截](https://support.huaweicloud.com/mgtg-dws/dws_01_72368.html) |

#### B. 海外云厂商与商业 PG 生态（SQL 级限流熔断几乎全面空白）

- **AWS RDS / Aurora PostgreSQL**：**无 SQL 级限流或熔断**。仅提供 [Amazon RDS Proxy](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/rds-proxy.html)（连接池与连接级削峰）、[`apg_plan_mgmt`](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/AuroraPostgreSQL.QueryPlanManagement.html)（执行计划防退化）及只读观测（Performance Insights；DevOps Guru 已进入停止新接入周期）。
- **Google Cloud SQL / AlloyDB**：**无通用 SQL 限流或熔断**。除托管连接池外，AlloyDB 仅在只读池节点提供窄范围的副本延迟读限流（[`google_storage.log_replay_throttle_read_transactions`](https://docs.cloud.google.com/alloydb/docs/troubleshoot/replication-issues)，延迟 >1s 时暂停读请求最长 1 分钟，触发 `HighLagThrottle` 等待事件）。
- **Azure Database for PG Flexible Server**：内置 PgBouncer；其 `connection_throttle.enable` 仅用于防暴力破解登录 IP 限流（且在 PG 18 中已废弃移除）。
- **EDB Postgres Advanced Server (EPAS)**：商业内核提供 [`EDB Resource Manager`](https://www.enterprisedb.com/docs/epas/latest/tools_utilities_and_components/database_administration_tools/edb_resource_manager_overview/)（按角色组限制 CPU 核占比 `cpu_rate_limit` 与脏页速率 `dirty_rate_limit`，通过让进程休眠降速而非熔断）和防注入的 [`SQL/Protect`](https://www.enterprisedb.com/docs/epas/latest/epas_security_guide/02_protecting_against_sql_injection_attacks/01_sql_protect_overview/)。
- **Supabase / Neon / Percona / Bytebase / NineData / CloudQuery**：前两者仅有连接池限流（[Neon 官方甚至教用户在应用层用表+咨询锁自己写限流](https://neon.com/guides/rate-limiting)）；后三者属于**发布前 SQL 审核（CI/CD）或人工运维堡垒机**，不拦截在线业务高频流量。

---

### 1.4 代理层 / 连接池 / 数据库防火墙替代品对比

| 工具 / 产品 | 定位 | 已有过载保护能力 | 对“SQL 熔断限流”的缺失点 | 一手来源 |
| :--- | :--- | :--- | :--- | :--- |
| **PgBouncer** | 轻量连接池（C，单线程） | `max_client_conn`、`default_pool_size`、`reserve_pool_size`、`query_wait_timeout`（粗粒度队列超载断连） | 不解析 SQL，无按 SQL 限流/拦截，无后端负载自适应 | [PgBouncer Config](https://www.pgbouncer.org/config.html) |
| **Odyssey (Yandex)** | 多线程高性能连接池（C） | 路由级 `pool_acquire_fail_fast`、独特的 **`soft_oom_limit`**（按限速查杀高 RSS 进程防 OOM）及 **`catchup_timeout`**（备库延迟熔断） | SQL 解析仅用于读写分离，不支持 SQL 规则封禁或限流 | [Odyssey Docs](https://github.com/yandex/odyssey/blob/master/docs/configuration/soft-oom.md) |
| **PgCat / Supavisor / Pgpool-II** | 池化/分片/读写分离 | 连接上限、健康检查故障摘除（`ban_time`）；注意 Pgpool 的 `black_query_pattern_list` **不拦截 SQL**，只是强制路由主库 | 均无 SQL 级限流、并发控制或过载熔断 | [PgCat](https://github.com/postgresml/pgcat/blob/main/CONFIG.md), [Supavisor](https://github.com/supabase/supavisor), [Pgpool-II](https://www.pgpool.net/docs/latest/en/html/runtime-config-load-balancing.html) |
| **PgDog（OSS / Enterprise）** | Rust 池化与分片代理 | 开源版仅连接超时与节点 `ban_timeout`；**付费企业版推出 [QoS](https://docs.pgdog.dev/enterprise_edition/qos/)**，按 `/* pgdog_qos: unit=... */` 注释标记统计预算并阻断/限流 | QoS 为闭源付费功能，且强依赖业务侧修改 SQL 加注释 | [PgDog Enterprise QoS](https://docs.pgdog.dev/enterprise_edition/qos/) |
| **ProxySQL（v3.0+ ~ v4.0.13）** | 开源 L7 SQL 代理（**代理层最强开源竞品**） | 已原生支持 PG 协议及 **Extended Query Protocol**；支持 `pgsql_query_rules`（`error_msg` 手动封禁、固定 `delay`、超时、缓存、路由至限连 hostgroup）、摘要白名单防火墙、节点 `shun_on_failures` 与新连接/带宽限速 | **仍无按 SQL 指纹的 `max_concurrency` 或 QPS 令牌桶限流**，也无基于 PG CPU/锁等待/负载的自适应熔断 | [ProxySQL PG Tables](https://proxysql.com/documentation/main-runtime/postgresql-tables/), [Extended Query Rules](https://proxysql.com/documentation/postgresql-applying-query-rules-in-extended-query-protocol/) |
| **Envoy (`postgres_proxy`) / Cilium** | 边车代理 / eBPF 网络层 | Envoy 为实验性 `v3alpha`（仅明文/终结 TLS，解析失败 **fail-open**），限流仅在 L4 TCP 层；Cilium 无 PG L7 解析 | 无法承担生产级 SQL 熔断限流 | [Envoy PG Filter](https://www.envoyproxy.io/docs/envoy/latest/configuration/listeners/network_filters/postgres_proxy_filter), [Cilium L7](https://docs.cilium.io/en/stable/security/policy/language/#layer-7-examples) |
| **DataSunrise / Imperva DAM** | 商业数据库安全防火墙 | 支持 PG 协议深度解析、正则/摘要拦截、时间窗频率限流（DataSunrise） | 商业高价、安全合规导向、引入重量级代理延迟，不感知 DB 内部过载与执行计划 | [DataSunrise PG Firewall](https://www.datasunrise.com/firewall/postgresql/) |

---

### 1.5 跨数据库标杆机制（值得借鉴的最佳设计思想）

其他成熟数据库早已给出了异常流量止损的“标准答案”，它们正是 PG 生态缺失的能力：

1. **AliSQL / PolarDB `DBMS_CCL`**（[官方文档](https://www.alibabacloud.com/help/en/rds/apsaradb-rds-for-mysql/use-statement-concurrency-control-ccl-rules)）：按 SQL 模板/关键字设置最大并发，`concurrency_count=0` 一键熔断；配合 `ccl_max_waiting_count` 与 `ccl_wait_timeout` 防止队列堆积和 DML 持锁死锁；规则严格本机生效不写 binlog，避免主从同步引发全集群误封。
2. **Oracle 19c+ SQL Quarantine**（[官方文档](https://docs.oracle.com/en/database/oracle/oracle-database/19/tgsql/quarantine-sql-plans.html)）：极具启发性的设计——当资源管理器杀掉一条失控慢 SQL 后，隔离的是**`(SQL 签名 + 执行计划 Hash)`** 而非 SQL 文本本身。后续撞上该糟糕计划的请求在**执行前以零代价立即熔断（`ORA-56955`）**；一旦加了索引或更新统计信息生成新计划，请求自动恢复放行！
3. **TiDB Resource Control & Runaway Queries**（[官方文档](https://docs.pingcap.com/tidb/stable/manage-runaway-queries)）：按耗时/扫描行数/RU 识别失控查询，提供 `DRYRUN`（观察）、`COOLDOWN`（降级最低优先级）、`SWITCH_GROUP`、`KILL` 四档动作，并支持 **`WATCH` 自动带 TTL 隔离名单**（精确/模板/计划维度），兼顾平滑降级与自动熔断恢复。
4. **CockroachDB Admission Control**（[官方文档](https://www.cockroachlabs.com/docs/stable/admission-control.html)）：监控节点 CPU 队列与存储引擎压缩压力自动做过载保护，且核心创新是 **Lock-Aware 优先级调度——优先放行已经持有锁的事务完成提交**，打破高过载下的“锁护航（Lock Convoy）雪崩”。
5. **Vitess (`vttablet`) Sidecar 多层防护**（[Query Throttler](https://vitess.io/docs/features/query-throttler/) / [VTTablet Reference](https://vitess.io/docs/reference/programs/vttablet/)）：展示了代理层独有的三板斧——**Query Consolidator（缓存击穿时将完全相同的并发读合并成 1 次回源）**、**Hot Row Protection（热点行更新在代理层排队串行化，不打爆 DB 锁与事务池）**，以及基于副本延迟/负载的自适应降级。

---

## 二、深度评估：为什么“纯 PG 插件”至今没跑出明星产品？

在决定做之前，必须正视**导致这一领域至今仍是空白的 5 大结构性死穴**：

### 1. 商业化最大硬伤：公有云托管 PG 的 `shared_preload_libraries` 分发墙
- 经核验 [AWS RDS/Aurora](https://docs.aws.amazon.com/AmazonRDS/latest/UserGuide/CHAP_PostgreSQL.Extensions.html)、[GCP Cloud SQL/AlloyDB](https://cloud.google.com/sql/docs/postgres/extensions)、[Azure Flexible Server](https://learn.microsoft.com/en-us/azure/postgresql/flexible-server/how-to-configure-shared-preload-libraries) 和 [阿里云 RDS PG](https://www.alibabacloud.com/help/en/apsaradb-for-rds/latest/extensions-supported-by-rds-postgresql) 官方文档：**四大公有云全部严禁用户上传和加载自定义 C/Rust `.so` 扩展**（AWS `pg_tle` 沙箱扩展亦不开放底层 planner/executor 共享内存钩子）。
- **商业影响**：这意味着一个纯 PG 插件，**天然无法触达 70%+ 使用云托管 PG 的商业付费客户**，潜在市场被严格压缩到：**自建 PG（IDC / 物理机 / K8s CloudNativePG / Patroni / Pigsty）**、**金融/政企信创私有化**，以及**被云厂商采购集成**。

### 2. 极高的生产信任门槛：PG 共享内存架构的“崩溃半径（Blast Radius）”
- 在 PostgreSQL 源码 [`postmaster.c` (`HandleChildCrash`)](https://github.com/postgres/postgres/blob/master/src/backend/postmaster/postmaster.c) 中，由于所有 backend 进程共享同一块 `shared_buffers` 与锁表内存，**只要插件在任意一个会话里发生一次空指针（`SIGSEGV`）、越界或 OOM，Postmaster 就会立刻 `SIGQUIT` 杀光全部在线连接并触发全实例 Crash Recovery**。
- **前车之鉴**：阿里云 RDS PG 自己都因为稳定性风险[下线废弃了 `sql_firewall` 插件](https://www.alibabacloud.com/help/en/rds/apsaradb-rds-for-postgresql/use-the-sql-firewall-extension)。DBA 的第一诉求是稳，极难接受给核心交易库安装一个年轻、闭源的第三方 C 插件。

### 3. 架构能力边界：插件挡不住“连接风暴”，且切忌盲抄 MySQL 排队
- **挡不住连接风暴**：大厂实践（[OpenAI 2026 扩展 PG 实践](https://openai.com/index/scaling-postgresql/)、[Figma](https://www.figma.com/blog/how-figmas-databases-team-lived-to-tell-the-scale/)、[GitLab](https://gitlab.com/gitlab-com/runbooks/-/blob/master/docs/pgbouncer/README.md)）一致证明，PG 突发短连接时，`fork()`、TLS 握手、TLB miss 与 `ProcArrayLock` 竞争在进入 `ExecutorStart_hook` 甚至 `ClientAuthentication_hook` 之前就能把 CPU 打满（参考 Andres Freund [连接扩展性分析](https://techcommunity.microsoft.com/t5/azure-database-for-postgresql/analyzing-the-limits-of-connection-scalability-in-postgres/ba-p/1757266)）。**插件无法替代 PgBouncer/Odyssey。**
- **PG 内核排队的致命陷阱**：MySQL（线程池）里做 `Concurrency control waiting` 队列很轻，但在 PG 的多进程模型中，每条排队的 SQL 都会**长期霸占一个 OS 进程与 `max_connections` 槽位**；如果该语句位于显式 `BEGIN` 事务内，排队等待还会**钉死 `xmin` 快照阻止 `VACUUM`、延长行锁持有时间并诱发死锁雪崩**！因此 PG 插件态熔断应以 **Fast-Fail 快速拒绝为主**，即便支持排队也必须严格限制最大队列深度和极短超时，且避让已持锁/长事务内语句。

### 4. PG 内核高并发工程坑（前人踩过的真雷）
- **热路径锁竞争**：`pg_stat_statements`（全局 `LWLock`）与 `pg_qos`（每条 SQL 全局独占 `LWLock` 线性扫描）在高 QPS 场景下自身就会变成 `LWLock` 瓶颈。熔断插件热路径必须使用**无锁原子操作（`pg_atomic_uint32/64`）+ 分片哈希表 + 进程本地只读规则快照（epoch 失效）**。
- **`queryid` 语义漂移**：PG 核心 `compute_query_id` 对表 OID 哈希，导致**临时表每次重建 `queryid` 都变**、**Schema 多租户不同 `search_path` 生成不同 `queryid`**、**跨 PG 大版本 `queryid` 不稳定**；且 PG 18 虽合并了字面量 `IN (1,2,3)`，但**绑定参数数组 `IN ($1,$2)` 仍不会合并**。纯靠 `queryid` 匹配存在盲区，必须辅以 SQL 模板指纹/表名/Role/Application 多维规则。
- **Hook 异常跳转导致计数泄漏**：SQL 报错、`statement_timeout` 或被 `pg_cancel_backend` 中断时，PG 通过 `siglongjmp` 直接跳过 `ExecutorEnd_hook`！如果不在 `RegisterXactCallback` / `RegisterSubXactCallback` 和 `before_shmem_exit` 中兜底释放并发槽位，并发计数会永久泄漏导致“假熔断锁死”。
- **重试风暴与控制面失联**：纯数据库侧 Fast-Fail 若遇到没有指数退避的业务客户端（参考 [DoorDash](https://careersatdoordash.com/failure-mitigation-for-microservices-an-intro-to-aperture/) 与 [Shopify Semian](https://shopify.engineering/circuit-breaker-misconfigured) 经验），客户端瞬间重连重试可能制造比慢 SQL 更猛的连接风暴；同时当 PG 彻底被打满时，如果管控规则需要走普通业务连接池下发，会出现阿里云 DAS 文档中提到的“连不上库导致限流下发失败”问题（需依赖 PG 16 `reserved_connections` 或类似华为紧急通道机制）。

### 5. 商业模式单点化风险
- 单独的“熔断限流”属于典型的**运维止血特性（Feature）而非完整平台（Product）**——平时业务不出故障时客户感觉不到价值，一旦出事才想起来，单独付费意愿低、客单价天花板低，且容易被云厂商内置或代理层吸收。

---

## 二（补充）、关键拷问：为什么各大云厂商“不做”PG 熔断？这是不是伪需求？

先澄清一个核心事实：**不是“云厂商都没做”，而是呈现出高度分裂的格局**：
- **国内三大云（阿里/腾讯/华为）全都做了 PG 的“手动挡 SQL 限流/熔断（CCL）”**（`rds_ccl`、`tencentdb_sql_throttling`、`rds_pg_sql_ccl`、PolarProxy SQL 限流），强证明“异常 SQL 止血”是真实生产痛点；
- 但 **AWS / GCP / Azure 连 MySQL 都不做引擎内 SQL 熔断**，且**国内三大云的 DAS / DBbrain 至今也没把“全自动自治限流”推到 RDS PG**。

拆解背后的四大真实原因，可以精准划清**真需求**与**伪需求**的边界：

1. **云厂商的 SLA 责权红线（不敢替客户“自动误杀”业务 SQL）**：
   - 客户烂 SQL 打挂数据库 → 责任在客户（且云厂商还能卖更高配规格 / Serverless 自动扩容）；
   - 云厂商自动熔断误杀核心下单/支付 SQL → 责任 100% 在云厂商，赔付 SLA + 信任危机。因此海外云严守“只做观测、连接池与弹性扩容，绝不替业务拒 SQL”的边界；国内云也只敢把手动开关交给客户自己点。
2. **存量体量与研发排期滞后**：国内云过去 10 年 80%+ 营收和大促事故全在 MySQL，PG 是近 3–4 年才快速起量，三大云才刚补齐 PG 手动 CCL，尚未将 MySQL 侧的自治闭环移植过来。
3. **PG 生态惯用“PgBouncer + Timeout”解决了 70% 问题，但留下 3 个致命死角（真正的刚需所在）**：
   - **同池“毒丸 SQL”污染**：大多数业务不会按每条 SQL 拆独立 PgBouncer 池，一条缓存击穿或报表慢 SQL 瞬间吃光整个 `default_pool_size`，连带拖死同池的核心交易——PgBouncer 对此无能为力，必须靠按 `query_id` 秒级止血。
   - **持续重试的退化慢 SQL**：上线烂 SQL 或计划退化每次打满 `statement_timeout` 才报错，100 并发持续重试即可把 CPU 锁死在 100%，而业务回滚往往需要 10–30 分钟，内核按 `query_id` 一键熔断只需 3 秒。
   - **只读备库被临时大查询打爆**：拖慢 WAL 回放与在线只读流量，需要直接在备库本地秒级止血。
4. **真需求 vs 伪需求分界线**：
   - **真需求（硬刚需）**：DBA 可控的**确定性止血手术刀**（按 `query_id` / `role` / `db` 秒级熔断、并发限制、平滑 QPS 限流 + Shadow 观察模式 + 重启不丢规则 + 备库直接可用）。
   - **高危伪需求陷阱**：**“默认开启的黑盒全自动熔断”**（没人敢让算法半夜自动杀任意核心 SQL）以及**试图替代 PgBouncer/微服务网关**。若未来引入自适应泄流，必须严格限定在显式声明的“可降级角色/只读池”内，且默认仅运行于 `shadow` 观察模式。

---

## 三、核心结论：到底值不值得做？

**结论不是简单的“值”或“不值”，而取决于你的核心目标是什么：**

| 你的目标定位 | 推荐指数 | 判断依据与可行路径 |
| :--- | :---: | :--- |
| **1. 独立做成闭源商业化 PG 插件直接卖 License** | ★☆☆☆☆（**不推荐**） | 被云厂商 `shared_preload_libraries` 墙切掉主流公有云市场；DBA 不敢在核心库装闭源 C 插件；单点功能难撑高客单价与独立商业化公司。 |
| **2. 做成开源社区明星插件（建立技术品牌 / 服务自建 PG / K8s 生态）** | ★★★★★（**非常值得**） | **原生开源 PG 生态在此方向存在 100% 真实空白**，现有尝试全为玩具/废弃/严重阉割。若以 PostgreSQL/Apache-2.0 协议开源一个**零锁竞争、防泄漏、支持 `queryid` CCL + Plan 隔离 + 自适应过载保护 + 规则持久化（克服三大云厂商重启丢失规则的痛点）**的高品质插件，配合 CloudNativePG / Pigsty / Patroni 打包分发，极易迅速成为 PG 社区刚需明星项目。 |
| **3. 商业化创业方向：面向云与自建的“PG 智能流量治理网关（Proxy-first + 插件可选增强）”** | ★★★★☆（**值得，但形态要升级**） | **用 Rust Proxy/连接池形态切入**（类似 PgDog Enterprise QoS + Vitess `vttablet` 能力带入 PG 生态）：天然兼容 AWS RDS / Cloud SQL / 阿里云 RDS，一口气解决**连接风暴 + SQL 级并发/QPS 限流 + 热点读合并（Consolidator）+ 热点行串行化 + 结合 PG 指标的自适应过载熔断**；而 PG 插件仅作为自建客户的高级探针（补充估算 Cost 拦截和精准 Plan Hash 隔离）。商业空间远大于纯插件。 |
| **4. 企业内部大规模自建 PG 的稳定性基建项目** | ★★★★★（**极高 ROI，强烈推荐**） | 如果你们自己运维大量自建 PG 集群，经常被慢 SQL、缓存击穿、研发上线烂查询或突发流量打挂，自研 `pgbreaker`（内核插件 + PgBouncer 联动 + 外部 Watchdog）并回馈开源，是投入产出比极高的工程项目。 |

---

## 四、如果决定做 `pgbreaker`（插件形态），MVP 与架构避坑指南

如果你明确目标是做 **PG 插件形态的 `pgbreaker`**（无论是走开源社区路线还是企业内自建基建），建议避开业界所有已暴露的坑，直接按以下差异化高水准设计：

### 4.1 差异化核心卖点（直击三大云厂商与现有开源工具的痛点）

1. **三层精准止损能力（覆盖 95% 打挂 PG 的真实场景）**：
   - **L1 静态护栏 + 估算代价拦截（Pre-Execution）**：按规则拒绝高危操作、超限 `total_cost` 查询，并支持按 `role` / `application_name` / `database` 豁免与优先级分级（保障核心交易与监控连接永不被误杀）。
   - **L2 精准 SQL 并发控制与限流（CCL + Token Bucket）**：支持按 **`queryid`**、**归一化 SQL 模板/表名/命令类型** 配置最大并发数（`max_concurrency`，设 0 即一键熔断）和 QPS/令牌桶限流；支持 **Extended Query Protocol**（挂载 `ExecutorStart_hook` 而非仅解析明文，彻底避开腾讯云/华为云的绑定变量盲区）。
   - **L3 自适应过载熔断 + 类 Oracle SQL Quarantine 闭环**：轻量级后台进程（Background Worker）低频采集活跃会话数、等待事件（如 LWLock/IO/Lock 队列）、备库延迟与系统负载写入共享内存；当节点进入过载水位时，自动按优先级降级/熔断非核心流量，并将反复触发超时/高代价的 **`(queryid, plan_hash)`** 自动加入带 TTL 的隔离名单（支持 `SHADOW / DRY_RUN` 影子模式先告警演练再切 `ENFORCE`）。
2. **规则持久化与 HA 零丢失**：规则存于系统表 + 共享内存热缓存，实例重启或主备切换后由 Background Worker 自动从表加载恢复到共享内存——**直接解决阿里云/腾讯云/华为云 PG CCL 重启丢规则的通病**。
3. **运维逃生舱设计**：
   - 必须提供 `SIGHUP` 热生效的全局紧急旁路开关（`pgbreaker.enabled = off`），出问题秒级退回零开销直通，**绝不需要重启 PG**。
   - 强制默认豁免 `superuser` 与 `pg_use_reserved_connections` 角色，防止自锁。

### 4.2 内核工程铁律（决定能不能进生产环境）

| 风险点 | 必须遵守的架构铁律 |
| :--- | :--- |
| **崩溃半径** | 优先考虑 **极致克制的 C**（零动态复杂分配、固定预分配共享内存边界检查）或 **Rust (`pgrx`)**（做好 FFI 边界 panic 捕获与降级 Fail-Open），严禁插件内部错误扩散导致后端 `SIGSEGV`；遵循“插件自身异常时一律 Fail-Open 放行”原则。 |
| **热路径锁竞争** | 严禁在 `ExecutorStart_hook` 中获取全局独占 `LWLock`！采用：**固定大小分片共享内存哈希表** + **`pg_atomic_uint32/64` 无锁计数** + **后端本地缓存规则表（全局原子 `rule_epoch` 变更时按需刷新）** + 后台 Worker 定期做指标采样与状态机评估，把每条 SQL 额外耗时压到微秒级以下。 |
| **槽位泄漏防护** | 挂钩 `ExecutorStart_hook` 申请槽位后，**严禁只依赖 `ExecutorEnd_hook` 释放**！必须同时注册 `RegisterXactCallback`（处理 `XACT_EVENT_ABORT`）、`RegisterSubXactCallback`（处理子事务回滚）以及 `before_shmem_exit`（处理进程意外退出），并维护 `nesting_level` 防止 PL/pgSQL 触发器/函数递归自锁。 |
| **拒绝深队列** | 默认 **Fast-Fail 快速报错**（自定义清晰 `SQLSTATE` 便于业务侧识别并做指数退避），如开启排队等待，严控单规则最大排队数与毫秒级超时；**对已进入多语句事务且持有写锁的会话默认豁免/优先放行**（借鉴 CockroachDB Lock-Aware 思想），防止锁护航雪崩。 |
| **多版本与协议覆盖** | 兼容 PG 15–18+；在 `ExecutorStart_hook`（覆盖缓存的 `PREPARE/EXECUTE` 与 Extended Query Protocol）与 `ProcessUtility_hook`（覆盖 `COPY`/`VACUUM`/`CREATE INDEX`/`REFRESH MATERIALIZED VIEW`）双点布防。 |

---

## 五、完整一手参考来源索引

### PostgreSQL 官方与社区源码
- PostgreSQL 19 Runtime Config (Client / Connection / Resource): https://www.postgresql.org/docs/current/runtime-config-client.html | https://www.postgresql.org/docs/current/runtime-config-connection.html | https://www.postgresql.org/docs/current/runtime-config-resource.html
- PostgreSQL Release Notes (16 / 17 / 18 / 19): https://www.postgresql.org/docs/16/release-16.html | https://www.postgresql.org/docs/17/release-17.html | https://www.postgresql.org/docs/18/release-18.html | https://www.postgresql.org/docs/19/release-19.html
- PostgreSQL `pg_stat_statements` & `compute_query_id`: https://www.postgresql.org/docs/current/pgstatstatements.html | https://www.postgresql.org/docs/current/runtime-config-statistics.html
- PostgreSQL Core Source (`postmaster.c`, `execMain.c`, `planner.c`, `analyze.c`, `utility.c`, `auth.c`): https://github.com/postgres/postgres
- `pgsql-hackers` — Admission Control / `query_work_mem` / `pg_stat_statements` LWLock contention: https://www.postgresql.org/message-id/4B38C1C5020000250002D9A5@gw.wicourts.gov | https://www.postgresql.org/message-id/179106756531.274884.9866634099979671297@gmail.com | https://www.postgresql.org/message-id/1AEEB240-9B68-44D5-8A29-8F9FDB22C801@yandex-team.ru

### 开源 PG 插件与衍生引擎仓库
- `pgexperts/pg_plan_filter`: https://github.com/pgexperts/pg_plan_filter
- `eradman/pg-safeupdate`: https://github.com/eradman/pg-safeupdate
- `viggy28/pg_savior`: https://github.com/viggy28/pg_savior
- `PG-Circuit/pg-circuit`: https://github.com/PG-Circuit/pg-circuit
- `procyberian/pg_qos` (fork of 404 `appstonia/pg_qos`) & Appstonia docs: https://github.com/procyberian/pg_qos | https://appstonia.com/pg_qos_resource_governor.html
- `peterrobert401/pg_workload` (`pg_governor`): https://github.com/peterrobert401/pg_workload
- `bisoftbilgi/bisoft-postgresql-toolkit` (`sql_firewall_rs`): https://github.com/bisoftbilgi/bisoft-postgresql-toolkit
- `uptimejp/sql_firewall` (stale): https://github.com/uptimejp/sql_firewall
- `cybertec-postgresql/pg_cgroups` (archived): https://github.com/cybertec-postgresql/pg_cgroups
- PolarDB for PostgreSQL OSS (`polar_resource_manager`): https://github.com/polardb/PolarDB-for-PostgreSQL
- openGauss (`GS_SQL_LIMIT` / WLM): https://github.com/opengauss-mirror/openGauss-server | https://docs.opengauss.org/en/docs/latest/database_reference/gs_sql_limit.html
- Apache Cloudberry Resource Groups: https://cloudberry.apache.org/docs/main/admin_guide/workload_mgmt/resource_groups.html

### 云厂商与商业数据库文档
- 阿里云 RDS PG `rds_ccl` / PolarDB PG SQL限流 / DAS 支持矩阵 / `sql_firewall` 废弃: https://help.aliyun.com/zh/rds/apsaradb-rds-for-postgresql/use-the-rds-ccl-extension-to-perform-sql-throttling-on-an-apsaradb-rds-for-postgresql-instance | https://help.aliyun.com/zh/polardb/polardb-for-postgresql/sql-throttling | https://help.aliyun.com/zh/das/product-overview/supported-database-engines-and-features | https://www.alibabacloud.com/help/en/rds/apsaradb-rds-for-postgresql/use-the-sql-firewall-extension
- 腾讯云 TencentDB PG SQL 限流 & DBbrain 功能矩阵: https://cloud.tencent.com/document/product/409/111196 | https://cloud.tencent.com/document/product/1130/49291
- 华为云 RDS PG `rds_pg_sql_ccl` / GaussDB 自治限流 / GaussDB(DWS) 异常熔断: https://support.huaweicloud.com/intl/zh-cn/usermanual-rds-pg/rds_09_0073.html | https://support.huaweicloud.com/usermanual-gaussdb/gaussdb_01_462.html | https://support.huaweicloud.com/intl/zh-cn/mgtg-dws/dws_01_72367.html | https://support.huaweicloud.com/mgtg-dws/dws_01_72368.html
- AWS RDS/Aurora PG Extensions & RDS Proxy & `pg_tle`: https://docs.aws.amazon.com/AmazonRDS/latest/UserGuide/CHAP_PostgreSQL.Extensions.html | https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/rds-proxy.html | https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/postgresql-pg-tle.html
- GCP Cloud SQL / AlloyDB Extensions & Replication Throttle: https://cloud.google.com/sql/docs/postgres/extensions | https://docs.cloud.google.com/alloydb/docs/troubleshoot/replication-issues
- Azure Flexible Server `shared_preload_libraries` & PgBouncer: https://learn.microsoft.com/en-us/azure/postgresql/flexible-server/how-to-configure-shared-preload-libraries | https://learn.microsoft.com/en-us/azure/postgresql/flexible-server/concepts-pgbouncer
- EDB EPAS Resource Manager & SQL/Protect: https://www.enterprisedb.com/docs/epas/latest/tools_utilities_and_components/database_administration_tools/edb_resource_manager_overview/ | https://www.enterprisedb.com/docs/epas/latest/epas_security_guide/02_protecting_against_sql_injection_attacks/01_sql_protect_overview/

### 代理层、跨库标杆与大厂稳定性工程实践
- PgBouncer / Odyssey / PgCat / PgDog QoS / Supavisor / ProxySQL / Envoy / DataSunrise: https://www.pgbouncer.org/config.html | https://github.com/yandex/odyssey/blob/master/docs/configuration/soft-oom.md | https://docs.pgdog.dev/enterprise_edition/qos/ | https://proxysql.com/documentation/main-runtime/postgresql-tables/ | https://www.envoyproxy.io/docs/envoy/latest/configuration/listeners/network_filters/postgres_proxy_filter | https://www.datasunrise.com/firewall/postgresql/
- 跨库标杆（AliSQL CCL / Vitess / Oracle SQL Quarantine / TiDB Runaway / CockroachDB Admission Control / OceanBase CCL）: https://www.alibabacloud.com/help/en/rds/apsaradb-rds-for-mysql/use-statement-concurrency-control-ccl-rules | https://vitess.io/docs/features/query-throttler/ | https://docs.oracle.com/en/database/oracle/oracle-database/19/tgsql/quarantine-sql-plans.html | https://docs.pingcap.com/tidb/stable/manage-runaway-queries | https://www.cockroachlabs.com/docs/stable/admission-control.html | https://en.oceanbase.com/docs/common-oceanbase-database-1000000001740523
- 大厂 PG 稳定性实践（OpenAI / GitLab / Figma / Notion / DoorDash / Shopify / Andres Freund）: https://openai.com/index/scaling-postgresql/ | https://about.gitlab.com/blog/2021/09/29/why-we-spent-the-last-month-eliminating-postgresql-subtransactions/ | https://www.figma.com/blog/how-figmas-databases-team-lived-to-tell-the-scale/ | https://www.notion.so/blog/the-great-re-shard | https://careersatdoordash.com/failure-mitigation-for-microservices-an-intro-to-aperture/ | https://shopify.engineering/circuit-breaker-misconfigured | https://techcommunity.microsoft.com/t5/azure-database-for-postgresql/analyzing-the-limits-of-connection-scalability-in-postgres/ba-p/1757266
