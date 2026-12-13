# livenessd

`livenessd` 是一个集中式存活性状态与 Webhook 服务。所有 HTTP/HTTPS/Ping 探测均由 `liveness-agent` 执行，livenessd 不主动探测目标。

## 架构

- **liveness-agent**：读取本地 YAML，按组调度探测，通过 gRPC 双向流注册组并批量上报实时结果。
- **livenessd**：校验 mTLS Agent 身份、保存组定义和当前状态、检测心跳超时、发送状态变化 Webhook。
- **传输安全**：双向 mTLS。客户端证书的 DNS SAN 必须等于 `agent_id`，也可使用 `spiffe://liveness/agent/<agent_id>` URI SAN。
- **存储**：只使用内存，不保存历史结果。Agent 断线时组定义保留；livenessd 重启后由 Agent 全量同步重建。

## 构建

要求 CMake 3.25+、支持 C++23 的编译器、Git、OpenSSL 开发库、zlib 开发库和 pthread。其他依赖由 CMake FetchContent 按固定版本获取。

推荐使用 CMake Presets（默认 `RelWithDebInfo`，独立构建目录，避免反复全量重编译）：

```bash
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

需要断点调试时：

```bash
cmake --preset debug
cmake --build --preset debug
```

ASan/UBSan：

```bash
cmake --preset asan
cmake --build --preset asan
ctest --preset asan
```

如果安装了 `ccache` 或 `sccache`，CMake 会自动启用编译器缓存。gRPC/protobuf
默认从源码构建，首次编译较慢；有发行版开发包时可优先使用系统包以减少构建量。

只校验配置：

```bash
./build/dev/livenessd --config configs/server.example.yaml --check-config
./build/dev/liveness-agent --config configs/agent.example.yaml --check-config
```

运行：

```bash
./build/dev/livenessd --config /etc/livenessd/server.yaml
./build/dev/liveness-agent --config /etc/livenessd/agent.yaml
```

先复制并修改 `configs/server.example.yaml` 和 `configs/agent.example.yaml`。示例中的证书路径和 Webhook 地址必须替换。生产环境应对私钥设置仅运行用户可读的权限。

## 配置

Agent 配置项：

- `agent_id`、`server_address` 和 `tls` 必填。
- `heartbeat_interval_ms`、重连退避、结果批次和队列上限控制连接行为。
- `groups` 中每组包含 `name`、`interval_ms`、`concurrency`、默认 `timeout_ms` 和 `targets`。
- Target 类型为 `http`、`https` 或 `ping`。HTTP 使用 `url`，Ping 使用 `host`。
- HTTP/HTTPS URL 支持 DNS 名、IPv4 和方括号 IPv6，例如 `https://[2001:db8::1]:8443/health`。
- Ping 同时支持 IPv4 和 IPv6；IPv6 可写为 `::1` 或 `[::1]`。
- HTTP 默认接受 200–399，默认验证证书和主机名。
- `concurrency` 是单组上限；不同组独立调度，同组不重叠运行。
- Agent 收到 SIGHUP 后重新加载组。监听地址、Agent 身份和 TLS 文件配置变更需要重启。

livenessd 配置项：

- `listen_address`、可选 `bind_address`（默认等于 `listen_address`）、服务端 TLS、心跳间隔及超时。
- IPv6 监听地址必须使用方括号形式，例如 `listen_address: "[::1]:50051"`。
- 配置文件严格校验未知字段和拼写错误；启动阶段会验证地址、URL、数值上限和 Webhook 设置。
- `allowed_agents` 非空时同时作为授权列表；为空时允许 CA 签发且 SAN 与 ID 匹配的任意 Agent。
- `limits` 限制单 Agent 组数、单组目标数和组并发。
- `webhooks` 支持多个 HTTP/HTTPS 接收端，每个有独立有界队列和重试策略。

## 状态语义

目标和组使用 `UP`、`DOWN`、`UNKNOWN`：

- 新目标和组初始为 UNKNOWN。
- 组内全部目标 UP 时组为 UP；至少一个 DOWN 时组为 DOWN；其余为 UNKNOWN。
- 组可配置 `failure_threshold`（默认 1，最大 100）：目标的连续失败次数达到该值才判为
  DOWN。未达标时保持原状态（首次探测即失败的仍为 UNKNOWN），因此单次探测抖动不会产生事件。
  恢复是立即的——一次成功即清零计数并判为 UP。阈值配置在组上，对该组所有目标生效。
- 普通目标 UP→DOWN 发送 `target.down`，DOWN→UP 发送 `target.recovered`。
- 普通组 DOWN 发送 `group.down`，恢复发送 `group.recovered`。
- Agent 心跳超时或连接断开时发送 `agent.down`，每组发送 `group.unknown`，但不发送逐目标 UNKNOWN 事件。
- Agent 离线期间继续本地探测，但结果直接丢弃，不缓存、不补报。
- Agent 重连发送 `agent.up`；组保持 UNKNOWN，直到新会话的新结果到达。旧结果不能直接恢复旧状态。
- livenessd 成功建立监听后发送一次 `server.started`；收到 SIGINT/SIGTERM 后发送一次
  `server.stopping`。这两个服务级事件用于标记进程生命周期，RPC 因服务端关机而结束时
  不再派生 `agent.down` 和 `group.unknown`。
- livenessd 重启不保留当前状态或历史，Agent 重连后重新建立状态和基线。

## Webhook

Webhook body 为 JSON，包括事件 ID、类型、Agent、组、目标、旧/新状态、时间、组 revision，以及目标结果的错误和耗时。
`server.started` / `server.stopping` 是服务级事件，不带 `agent_id`、`group_name`、`target_id` 或
`targets`，`group_revision` 为 0。接收端应把它们记录为服务端生命周期，而不是 agent 掉线。

组级事件（`group.down` / `group.recovered` / `group.unknown`）额外携带 `targets` 数组，给出该组内
每个目标的当时状态，接收端无需再查询就能知道“组挂了，具体是谁挂了、最近一次探测是什么时候”。

| 字段 | 说明 |
|---|---|
| `target_id` | 目标 ID |
| `health` | 事件产生时的当前状态：`UP` / `DOWN` / `UNKNOWN` |
| `last_known_health` | 最近一次真实探测到的 `UP`/`DOWN`（断线后仍保留历史值） |
| `observed_at_unix_ms` | Agent 侧探测时间，从未探测过为 `0` |
| `updated_at_ms` | livenessd 侧最后更新该目标状态的时间 |
| `duration_ms` / `error` | 该目标最近一次探测的耗时与错误 |
| `url` / `host` | 目标定义（HTTP/HTTPS 用 `url`，PING 用 `host`） |
| `consecutive_failures` | 距上次成功的连续失败次数（为 0 时省略），可用于观察目标离阈值还有多远 |
| `reset_by_configuration` | 仅当目标定义变更导致状态重置为 `UNKNOWN` 时出现且为 `true` |

顶层同时给出计数 `targets_down` / `targets_up` / `targets_unknown`。`agent.down`、`agent.up`、
`target.down`、`target.recovered` 仍是单实体事件，不带 `targets` 数组（目标自身的耗时和错误直接放在顶层）。

请求头包括：

- `Content-Type: application/json`
- `X-Liveness-Event-Id: <event id>`
- `X-Liveness-Signature: sha256=<hex HMAC-SHA256>`（配置 `signing_secret` 时）

每个端点独立异步发送。仅 HTTP 2xx 视为成功。失败使用指数退避和随机抖动重试；同一事件 ID 贯穿所有重试。队列满时合并同一实体的待发送事件，其他事件丢弃并计数。队列与重试不持久化，livenessd 重启会丢失未发送事件。

## Ping 权限

Agent 优先尝试 Linux ICMP/ICMPv6 datagram socket，再尝试 raw socket，并会按 DNS 返回顺序尝试 IPv4/IPv6 地址。若系统 `ping_group_range` 不允许 datagram Ping，可通过 systemd 单元仅授予 `CAP_NET_RAW`：

```ini
AmbientCapabilities=CAP_NET_RAW
CapabilityBoundingSet=CAP_NET_RAW
NoNewPrivileges=true
```

不需要以 root 运行整个 Agent。

## 部署

`deploy/systemd/` 提供服务单元示例。安装二进制、配置和证书后：

```bash
systemctl daemon-reload
systemctl enable --now livenessd liveness-agent
```

## 开发

- `integration_test` 覆盖 IPv4/mTLS/Webhook 正常路径。
- `integration_test_ipv6` 覆盖 IPv6 监听与 IPv6 探测；无 IPv6 loopback 的环境会跳过。
- `LIVENESS_REQUIRE_PING=1 ./build/dev/ping_test` 会强制要求真实 ICMPv4/ICMPv6 回显成功。

详细连接和状态协议见 `docs/protocol.md`。

## License

本项目采用 MIT 许可证，见 `LICENSE`。直接第三方依赖及其许可证见 `NOTICE`。
