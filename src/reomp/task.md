# ReOMP Replay 检查点重启任务说明（task.md）

## 1. 目标

为 ReOMP 的 replay 模式增加检查点重启能力，支持以下能力：

1. 运行中周期或事件触发创建检查点。
2. 异常退出后可从最近检查点恢复继续 replay。
3. 恢复后行为与不中断 replay 一致（事件序一致、无死锁、无错位读）。
4. 不改变现有 record 文件格式，且不影响未启用检查点的 replay。

---

## 2. 背景与问题定义

当前 ReOMP replay 依赖记录文件驱动，但中途中断后只能从头 replay。  
仅保存记录文件本身不足以中途恢复，必须同步保存：

1. 记录文件读取偏移（每线程/每rank）。
2. gate 运行时内存状态（等待条件、嵌套计数、当前线程等）。
3. 关键配置与文件一致性校验信息。

---

## 3. 范围

### 3.1 本期范围

1. 仅支持 ReOMP replay 模式（REOMP_MODE=1）。
2. 支持 method:
- 0: clock_concurrent
- 1: clock
- 2: tid
- 3: sclock
3. 支持单机多线程及 MPI rank 内部恢复（每个 rank 独立恢复）。

### 3.2 非本期范围

1. 不提供应用内存镜像恢复（不替代 DMTCP/BLCR）。
2. 不覆盖 REMPI 模块检查点。
3. 不改动 record 文件内容格式。

---

## 4. 核心技术需求

检查点文件将保存在指定目录下，由用户在命令行中输入。每个线程的检查点文件命名由进程号线程号 + .ckpt组成。

## 4.1 检查点数据必须项

### A. 全局元数据

1. schema_version
2. reomp_method
3. reomp_mode（必须为 replay）
4. rank
5. omp_num_threads
6. num_locks
7. checkpoint_time_ns

### B. 记录文件状态

1. 文件路径（按 rank/tid）
2. 文件身份信息（size, mtime, 可选 hash）
3. 当前读取偏移（offset）

### C. gate 内存状态（必须）

#### clock/cclock/sclock 族

1. current_tid
2. nest_num[tid]
3. current_clocks[lock_id]

#### tid 方法

1. replay_thread_num
2. current_tid
3. nest_num
4. 共享记录文件偏移

### D. 一致性校验字段

1. endianness
2. sizeof(int), sizeof(size_t)

---

## 4.2 安全点要求

检查点只能在安全点创建：

1. 不在 reduction 中间态（避免 in_brb/in_arb/out_bre/out_are 之间切断）。
2. 所有工作线程达到 gate 可暂停状态。
3. 不存在未完成的偏移更新与状态推进竞争。

若当前不可创建，检查点请求必须延迟到下一安全点。

---

## 4.3 触发方式

1. 事件触发（每 N 次 gate 事件）。
2. API 显式触发（便于测试）。

---

## 4.4 恢复流程要求

1. 读取 checkpoint 文件。
2. 校验 method/线程数/num_locks/记录文件身份。
3. 打开记录文件并 seek 到对应偏移。
4. 恢复 gate 状态。
5. 放行线程继续 replay。
6. 任一校验失败必须拒绝恢复并报错退出（不可“猜测恢复”）。

---

## 5. 实现路线

## 5.1 目录与模块建议

新增模块：

1. src/reomp/reomp_replay_ckpt.h
2. src/reomp/reomp_replay_ckpt.cpp

新增职责：

1. checkpoint 数据结构定义与版本管理。
2. 原子写入（tmp + rename）。
3. 恢复与一致性校验。
4. 对 gate 的 save/restore 钩子。

---

## 5.2 运行时接入点

1. 初始化阶段：reomp_init 后初始化 ckpt 子系统。
2. replay 主循环中：在 gate in/out 路径插入 checkpoint request 检查。
3. finalize 阶段：关闭/清理 checkpoint 子系统。

---

## 5.3 gate 侧改造

### clock/cclock/sclock

增加接口：

1. reomp_gate_clock_export_state(...)
2. reomp_gate_clock_import_state(...)

导出/导入：

1. current_tid
2. nest_num[]
3. current_clocks[]
4. scheduling_clocks[]（可选）

并暴露每 tid 文件当前偏移获取/设置接口。

### tid

增加接口：

1. reomp_gate_tid_export_state(...)
2. reomp_gate_tid_import_state(...)

导出/导入：

1. replay_thread_num
2. current_tid
3. nest_num
4. 共享记录文件偏移

---

## 5.4 文件格式建议（v1）

建议采用二进制结构 + TLV 扩展区：

1. Header 固定区：
- magic
- schema_version
- method
- rank
- nthreads
- nlocks
- section_offsets
2. Section:
- global_meta
- file_offsets[]
- gate_state
- checksum

保证后续 schema 可扩展且向后兼容。

---

## 5.5 容错与原子性

1. 写入流程：task.ckpt.tmp -> fsync -> rename(task.ckpt)
2. 双文件轮换：task.ckpt.A / task.ckpt.B
3. 加载时优先最新且校验通过者。

---

## 6. 配置项（新增环境变量）

1. REOMP_REPLAY_CKPT_ENABLE=0/1
2. REOMP_REPLAY_CKPT_DIR=<path>
3. REOMP_REPLAY_CKPT_EVENT_INTERVAL=<N>
4. REOMP_REPLAY_RESTORE_FROM=latest|<file>

---

## 7. 验收标准

1. 基线一致性
- 不启用检查点时，行为与当前版本一致。

2. 恢复正确性
- replay 中随机 kill，恢复后结果与不中断 replay 一致。

3. 稳定性
- 100 次中断恢复成功率 >= 99%。

4. 性能
- 默认 30s 周期下总体开销 <= 3%。

5. 安全性
- 记录文件身份不一致时必须拒绝恢复。

---

## 8. 测试计划

## 8.1 单元测试

1. checkpoint 序列化/反序列化。
2. 偏移保存与 seek 恢复。
3. schema 兼容与错误注入测试。

## 8.2 集成测试

1. method=clock/cclock/sclock/tid 全覆盖。
2. critical/reduction/atomic/data-race 场景回归。
3. 多线程规模：1/2/4/8/16。

## 8.3 故障注入测试

1. checkpoint 文件截断/损坏。
2. record 文件被替换。
3. method/线程数不一致恢复。

---

## 9. 里程碑

## M1（最小可用）

1. method=clock
2. 手动触发 checkpoint
3. 单 checkpoint 文件
4. 基本恢复能力

## M2（增强）

1. 周期触发 + 信号触发
2. 双文件轮换
3. cclock/sclock 支持

## M3（完整）

1. tid 支持
2. 完整一致性校验
3. 压测与长稳验证
4. 文档与示例脚本完善

---

## 10. 风险与对策

1. 风险：非安全点快照导致恢复死锁
- 对策：严格安全点协议 + 延迟触发

2. 风险：文件偏移与内存状态不一致
- 对策：快照时全局停顿（短暂停）并统一落盘

3. 风险：版本升级导致不兼容
- 对策：schema version + 兼容解析器

4. 风险：性能抖动
- 对策：降低触发频率，异步准备、同步短提交

---

## 11. 交付物

1. checkpoint 运行时代码（reomp_ckpt.*）
2. gate 导出/导入接口改造
3. 环境变量与使用说明
4. 测试用例与回归脚本
5. 设计文档与故障处理手册