# ReOMP Replay 检查点重启与 VELOC 协作需求说明

## 1. 目标

为 ReOMP 的 replay 模式增加可恢复能力，并与 VELOC 应用级检查点工具协作，支持以下目标：

1. 运行中能够在安全点创建检查点。
2. 进程异常退出后，可从最近一次有效检查点恢复并继续 replay。
3. 恢复后的 replay 事件序、线程阻塞关系、record 读取偏移与恢复前一致。
4. ReOMP 本身不保存应用内存镜像，应用级状态由 VELOC 负责保存与恢复。
5. 不改变现有 record 文件格式，且不影响未启用 checkpoint 的 replay。

---

## 2. 背景与问题定义

当前 ReOMP replay 依赖 record 文件驱动。单独保存 ReOMP 的 gate 状态和 record 偏移，只能恢复 replay 运行时状态，不能恢复应用的栈、堆、OpenMP 运行时对象、局部变量和业务状态。

因此需要将恢复职责拆分为两层：

1. VELOC 负责保存和恢复应用级状态。
2. ReOMP 负责保存和恢复 replay 所需的运行时状态、gate 状态和 record 文件偏移。

只有两者配合，才能实现进程中断后从最近检查点继续 replay。

---

## 3. 范围

### 3.1 本期范围

1. 仅支持 ReOMP replay 模式（`REOMP_MODE=1`）。
2. 支持 method：
- `0`: clock_concurrent
- `1`: clock
- `2`: tid
- `3`: sclock
3. 支持单机多线程和 MPI rank 内部恢复。
4. 支持与 VELOC 的应用级 checkpoint/restart 流程集成。
5. 支持最新检查点恢复、显式 checkpoint 请求和安全点延迟提交。

### 3.2 非本期范围

1. 不替代 VELOC 的应用内存恢复能力。
2. 不覆盖 REMPI 模块检查点。
3. 不改变 record 文件内容格式。
4. 不要求恢复时自动修复应用逻辑错误或数据竞争。

---

## 4. 总体协作模型

### 4.1 责任划分

#### VELOC 负责

1. 保存和恢复应用级内存状态。
2. 提供应用级 checkpoint/restart 接口。
3. 管理 checkpoint 版本、持久化路径和恢复入口。
4. 在恢复时重建应用内存布局、业务数据和必要的运行上下文。

#### ReOMP 负责

1. 保存和恢复 replay 运行时状态。
2. 保存和恢复 record 读取偏移。
3. 保存和恢复 gate 内部状态。
4. 在恢复后继续按照 record 驱动 replay。

### 4.2 恢复顺序要求

恢复时必须遵循以下顺序：

1. VELOC 确认存在可恢复 checkpoint。
2. VELOC 执行 `Restart_begin` / `Recover_mem` / `Restart_end`，恢复应用级状态。
3. 应用恢复到可以重新进入 replay 的状态后，再恢复 ReOMP checkpoint。
4. ReOMP 恢复 gate 状态和 record 偏移。
5. 重新进入 replay 主流程。

不允许在应用内存尚未恢复完成时，提前让 ReOMP 进入 replay 读取 record。

---

## 5. ReOMP 检查点重启需求

### 5.1 目标能力

1. 支持在 replay 运行期间周期性或事件触发创建检查点。
2. 支持中断后从最近一次有效 checkpoint 恢复。
3. 支持恢复后继续读取 record 文件，不出现错位读。

### 5.2 检查点数据必须项

#### A. 全局元数据

1. schema_version
2. reomp_method
3. reomp_mode（必须为 replay）
4. rank
5. omp_num_threads
6. num_locks
7. checkpoint_time_ns
8. run/session 标识（推荐）

#### B. 记录文件状态

1. 文件路径（按 rank/tid）
2. 文件身份信息（size、mtime，必要时 hash）
3. 当前读取偏移（offset）

#### C. gate 内存状态

##### clock / cclock / sclock

1. current_tid
2. nest_num[tid]
3. current_clocks[lock_id]
4. 可选 scheduling_clocks[lock_id]

##### tid

1. replay_thread_num
2. current_tid
3. nest_num
4. 共享记录文件偏移

#### D. 一致性校验字段

1. endianness
2. sizeof(int)
3. sizeof(size_t)
4. 版本号
5. method 与当前运行时一致性
6. 线程数与当前运行时一致性

### 5.3 安全点要求

检查点只能在安全点创建：

1. 不在 reduction 中间态。
2. 所有工作线程达到 gate 可暂停状态。
3. 不存在未完成的偏移更新与状态推进竞争。
4. 如果当前不可创建，必须延迟到下一安全点。

### 5.4 触发方式

1. 事件触发：每 N 次 gate 事件触发一次检查点。
2. API 显式触发：便于测试和故障注入。
3. 外部信号触发：可选，用于运维和压测。

### 5.5 恢复流程要求

1. 读取 checkpoint 文件。
2. 校验 method、线程数、num_locks、rank 和 record 文件身份。
3. 打开 record 文件并 seek 到对应偏移。
4. 恢复 gate 状态。
5. 放行线程继续 replay。
6. 任一校验失败必须拒绝恢复并报错退出，不可猜测恢复。

---

## 6. VELOC 协作需求

### 6.1 VELOC 接入目标

ReOMP replay checkpoint 必须能够与 VELOC 的应用级 checkpoint/restart 形成固定配合流程。VELOC 负责应用状态，ReOMP 负责 replay 状态。

### 6.2 VELOC 接口使用约束

应用侧必须按照以下逻辑调用 VELOC：

1. 初始化阶段调用 VELOC 初始化接口。
2. 每次 checkpoint 前先确认 replay 已处于 ReOMP 安全点。
3. VELOC checkpoint 期间，ReOMP 不得切换到新的非安全 gate 状态。
4. 恢复时优先通过 VELOC 恢复应用内存，再恢复 ReOMP 状态。

### 6.3 VELOC checkpoint 建议流程

应用侧推荐流程如下：

1. `VELOC_Checkpoint_begin(name, version)`
2. 保存应用级状态（由 VELOC 负责）
3. 保存或同步 ReOMP replay 状态（由 ReOMP 负责，通常通过 ReOMP 的显式触发接口或安全点自动提交）
4. `VELOC_Checkpoint_end(success)`

### 6.4 VELOC restart 建议流程

应用侧推荐流程如下：

1. `VELOC_Restart_test(name, version)`
2. `VELOC_Restart_begin(name, version)`
3. `VELOC_Recover_mem()`
4. 恢复 ReOMP replay checkpoint
5. `VELOC_Restart_end(success)`
6. 重新进入 replay 主流程

### 6.5 VELOC 与 ReOMP 的一致性要求

1. VELOC 版本号与 ReOMP checkpoint 版本号必须可关联。
2. VELOC 恢复出来的应用状态必须与 ReOMP 恢复出来的 record 偏移匹配。
3. 如果 VELOC 恢复成功但 ReOMP 恢复失败，必须整体判定为恢复失败并退出。
4. 如果 ReOMP checkpoint 与 VELOC checkpoint 不属于同一 run/session，必须拒绝恢复。
5. 不允许在 VELOC 恢复应用内存之前，让 ReOMP 继续读取 record。

### 6.6 目录与文件协作要求

1. VELOC 的 scratch/persistent 路径与 ReOMP checkpoint 目录必须可独立配置。
2. 推荐每次实验使用独立 run 目录，将 VELOC 产物和 ReOMP 产物隔离。
3. ReOMP checkpoint 文件应能被 VELOC checkpoint 版本号或 run-id 追踪。
4. 恢复时应优先从当前 run 对应的目录寻找 checkpoint，而不是全局 latest。

---

## 7. 文件格式建议（ReOMP 侧 v1）

建议采用二进制结构 + TLV 扩展区：

1. Header 固定区：
- magic
- schema_version
- method
- rank
- nthreads
- nlocks
- run/session id
- section_offsets

2. Section：
- global_meta
- file_offsets[]
- gate_state
- checksum

说明：

1. 文件格式必须可扩展。
2. 必须支持后续增加字段而不破坏旧版本解析。
3. 必须支持对损坏或截断文件进行拒绝恢复。

---

## 8. 容错与原子性

1. 写入流程：`task.ckpt.tmp -> fsync -> rename(task.ckpt)`。
2. 双文件轮换：`task.ckpt.A / task.ckpt.B`。
3. 加载时优先校验通过且更接近当前 run 的文件。
4. 选择 latest 时要避免使用接近 EOF 的边界快照。
5. 如果 checkpoint 余量不足，应跳过并选择更早但更安全的 checkpoint。

---

## 9. 配置项

### 9.1 ReOMP 新增环境变量

1. `REOMP_REPLAY_CKPT_ENABLE=0/1`
2. `REOMP_REPLAY_CKPT_DIR=<path>`
3. `REOMP_REPLAY_CKPT_EVENT_INTERVAL=<N>`
4. `REOMP_REPLAY_RESTORE_FROM=latest|<file>`
5. `REOMP_REPLAY_CKPT_MIN_REMAINING=<bytes>`

### 9.2 VELOC 相关配置

1. `VELOC` 的 scratch 路径应可配置到节点本地目录。
2. `VELOC` 的 persistent 路径应可配置到持久化目录。
3. VELOC 的版本号策略必须与 ReOMP checkpoint 版本号兼容。
4. 当 VELOC 用于恢复时，必须确保其配置文件与 ReOMP 实验脚本一致。

---

## 10. 验收标准

### 10.1 基线一致性

- 不启用 checkpoint 时，行为与当前版本一致。

### 10.2 恢复正确性

- replay 中随机 kill，结合 VELOC 恢复后结果与不中断 replay 一致。
- 恢复后不会发生错位读、死锁或过早 EOF。

### 10.3 稳定性

- 100 次中断恢复成功率 >= 99%。

### 10.4 性能

- 默认周期下总体开销 <= 3%。

### 10.5 安全性

- 记录文件身份不一致时必须拒绝恢复。
- VELOC 版本和 ReOMP checkpoint 不一致时必须拒绝恢复。
- 非同一 run/session 的 checkpoint 不允许混用。

---

## 11. 测试计划

### 11.1 单元测试

1. checkpoint 序列化/反序列化。
2. 偏移保存与 seek 恢复。
3. schema 兼容与错误注入测试。
4. latest 选择策略测试。

### 11.2 集成测试

1. method=clock/cclock/sclock/tid 全覆盖。
2. critical/reduction/atomic/data-race 场景回归。
3. 多线程规模：1/2/4/8/16。
4. VELOC + ReOMP 联合 checkpoint/restart 测试。

### 11.3 故障注入测试

1. checkpoint 文件截断/损坏。
2. record 文件被替换。
3. method/线程数不一致恢复。
4. VELOC checkpoint 与 ReOMP checkpoint 不同 run 的恢复拒绝测试。
5. kill 后重启场景下 latest 误选旧文件测试。

---

## 12. 里程碑

### M1（最小可用）

1. method=clock
2. 手动触发 checkpoint
3. 单 checkpoint 文件
4. 基本恢复能力
5. 与 VELOC 的最小协作链路

### M2（增强）

1. 周期触发 + 信号触发
2. 双文件轮换
3. cclock/sclock 支持
4. VELOC 联合恢复流程稳定化

### M3（完整）

1. tid 支持
2. 完整一致性校验
3. 压测与长稳验证
4. 文档与示例脚本完善
5. VELOC 协同实验脚本完善

---

## 13. 风险与对策

1. 风险：非安全点快照导致恢复死锁
- 对策：严格安全点协议 + 延迟触发

2. 风险：文件偏移与内存状态不一致
- 对策：快照时全局停顿并统一落盘

3. 风险：VELOC 与 ReOMP 恢复顺序错误
- 对策：强制规定 VELOC 先恢复、ReOMP 后恢复

4. 风险：进程重启后误选旧 checkpoint
- 对策：按 run/session 隔离目录，恢复时优先本 run 文件

5. 风险：版本升级导致不兼容
- 对策：schema version + 兼容解析器

6. 风险：性能抖动
- 对策：降低触发频率，异步准备、同步短提交

---

## 14. 交付物

1. ReOMP checkpoint 运行时代码（reomp_replay_ckpt.*）
2. gate 导出/导入接口改造
3. ReOMP + VELOC 协作说明
4. 实验脚本与回归脚本
5. 测试用例与故障处理手册
6. 设计说明文档
