# Agent 控制协议

协议版本为 1，定义位于 `proto/liveness.proto`。Agent 主动连接 livenessd，使用一条 gRPC 双向流和双向 mTLS。

## 会话

1. Agent 首条消息必须为 `Hello`，包含 `agent_id` 和协议版本。
2. livenessd 要求客户端证书 SAN 与 `agent_id` 匹配，并检查 `allowed_agents`。
3. 成功后返回新的随机 `session_id` 和建议心跳间隔。
4. Agent 发送全量 `GroupSnapshot`。中心完整校验并应用后返回 `GroupSnapshotAck`。
5. 只有当前 revision 被接受后，Agent 才发送该 revision 的新结果。

每次连接对应新会话。旧会话断开、重连或迟到消息不能修改新会话状态。Agent 替换在线会话时，中心重置当前健康状态但保留组定义。

## 心跳和超时

`Heartbeat`、`GroupSnapshot` 和有效连接上的结果流都用于维护会话活性。livenessd 后台检查最后接收时间，超过 `heartbeat_timeout_ms` 即判定 OFFLINE。

判定 OFFLINE 后：

- 产生 Agent Down 和逐组 UNKNOWN 事件。
- 保留组配置及 last-known 状态。
- 当前组和目标状态置为 UNKNOWN。
- `group.unknown` 事件内嵌该组每个目标的 `health=UNKNOWN`、`last_known_health` 和
  `observed_at_unix_ms`，因此断线不会抹掉最后一次真实探测的证据。
- 原会话即使之后恢复，也必须通过新结果重新建立健康状态。

## 服务端生命周期

livenessd 成功建立 gRPC 监听后发布一次 `server.started`，状态为 `STARTING -> RUNNING`；收到
SIGINT/SIGTERM 后、关闭 RPC 前发布一次 `server.stopping`，状态为 `RUNNING -> STOPPING`。
这两个事件不带 `agent_id`、组或目标字段，`group_revision` 为 0。

服务端进入关机状态后，RPC 流关闭仍会更新内存中的 agent 状态，但不再发布由此次关机派生的
`agent.down` 和 `group.unknown`。心跳超时及服务运行期间的异常断流仍按上节规则产生事件。
`server.started` 和 `server.stopping` 走相同的 Webhook 签名、队列和重试通道。

## 配置快照

快照是全量替换，而不是增量命令：

- `revision` 在 Agent 内单调递增。
- 同一 revision 重放是幂等成功，不重置状态。
- 组名、目标 ID 在 Agent 内必须唯一。
- 任何组非法或超过资源限制时，整份快照不应用，并逐组返回错误。
- 在线热更新保留定义未变化目标的状态；新增或定义变化的目标重置为 UNKNOWN。
- `Group.failure_threshold` 随快照下发，对该组所有目标生效；未设置（0）等价于 1。
  判定在中心侧完成，Agent 只上报单次探测结果。
- 删除的组和目标从当前状态移除；Agent 断线本身不删除它们。

## 结果

`ResultBatch` 包含 `session_id`、递增 `sequence` 和一组 `ProbeResult`。每条结果包含唯一 `result_id`、组名、组 revision、目标 ID、UP/DOWN、耗时、错误和观测时间。

中心逐条处理结果：

- 旧 session、未知组或目标、非当前 revision、重复 result ID 均拒绝。
- `ResultBatch.sequence` 必须在会话内严格递增；重复或倒退的批次会被拒绝。
- 单条拒绝不影响批次内其他有效结果。
- result ID 去重集合有界，使用 FIFO 淘汰。
- 中心返回本批 accepted/rejected 数量。
- Agent 离线期间的结果不排队；断连时未发送队列清空。

## 流控与安全

Agent 的结果队列和批次大小均有上限。中心 gRPC 消息大小有上限，组数、目标数和并发也有限额。Webhook 发送在独立队列中执行，不能阻塞控制流。

mTLS 提供传输加密和双向身份认证。`agent_id` 不只信任 Hello 中的声明，还必须与已验证证书 SAN 匹配。
