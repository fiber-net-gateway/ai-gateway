# sensitive-app CAT 链路对接说明（hi-trace 传播头消费指南）

状态：**网关侧已上线**（2026-11-19，实例 172.28.2.113），待 sensitive-app 侧按本文对接。
配套接口契约见 `sensitive-app-detect-api.md`（v1）；本文只讲链路追踪，不涉及业务字段。

## 1. 背景与目标

网关（ai-gateway 数据面，CAT domain `fiber-ai-server`）在每个开启了敏感信息过滤的 LLM
请求里调用一次 `POST /sensitive-app/api/v1/detect`。此前该调用不带任何链路上下文，CAT
页面上两端各看各的树，无法回答"这一次请求里，检测服务内部花了多少时间、卡在哪一步"。

网关现已按公司 hi-trace 头规范在检测调用上注入 CAT 消息树上下文。sensitive-app 消费这些
头、把自己上报的事务**续接**到同一棵消息树上之后，CAT 页面即可从网关的请求树一路下钻到
检测服务内部（规则匹配、内部子调用等），看到完整执行过程与耗时分布。

## 2. 网关侧已完成的动作

- 每次 detect 调用（HTTP 头，大小写不敏感的常规 HTTP 语义）携带
  `HI-TRACE-ID` / `HI-SPAN-ID-PARENT` / `HI-SPAN-ID`，可选携带 `traceparent` / `tracestate`
  （两者均为网关从原始调用方原样透传的 W3C 头，见 3.1）；
- 网关自己的 CAT 树里，`LLM.Sensitive` 事务下新增一条 `RemoteCall` 事件，data 为发给
  sensitive-app 的 `HI-SPAN-ID` 值——这是两棵树在 CAT 页面上的拼接点；
- 头注入为尽力而为：网关 CAT 关闭或上下文异常时不发送，**绝不影响**检测请求本身。

## 3. 传播头契约

### 3.1 头定义

| 头                  | 语义                                                                                                                                                               | sensitive-app 的处理                                          |
| ------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------- |
| `HI-TRACE-ID`       | 全链路根消息 id（root message id），整条链唯一                                                                                                                     | 原样作为本请求 CAT 树的 `rootMessageId`                       |
| `HI-SPAN-ID-PARENT` | 直接调用方（网关根事务）的消息 id，即本服务的父 span                                                                                                               | 原样作为本请求 CAT 树的 `parentMessageId`                     |
| `HI-SPAN-ID`        | **调用方为本请求预分配的消息 id**（不是调用方自己的 span）                                                                                                         | 原样作为本请求 CAT 树的 `messageId`——这是最关键的一条，见 3.3 |
| `traceparent`       | W3C Trace Context `00-<32 hex trace-id>-<16 hex parent-id>-<2 hex flags>`（网关从原始调用方透传，不改写、不生成；仅 version `00` 原样放行，其他版本/非法值不下发） | 不解析；不识别则原样向下游透传或忽略                          |
| `tracestate`        | W3C tracestate 风格的附加上下文（网关从原始调用方透传，≤ 512 字节）                                                                                                | 不解析；不识别则原样向下游透传或忽略                          |

三个 id 均为 CAT 消息 id，格式见 3.2。值只做原样使用，**不需要也不应该**解析其内部结构。
`traceparent`/`tracestate` 只在网关同时下发三个 CAT 头时才会出现；网关不会把 CAT id 换算成
W3C id（两者各自独立，CAT 树拼接仍以 3.1 的三个 id 为准）。

### 3.2 消息 id 格式

`<domain>-<ip-hex>-<hour>-<seq>`，例：`fiber-ai-server-ac1c0271-498630-30391`

| 段     | 含义                                         | 示例                      |
| ------ | -------------------------------------------- | ------------------------- |
| domain | 生成方上报 CAT 的应用名                      | `fiber-ai-server`         |
| ip-hex | 生成方机器 IP 的十六进制小写（IPv4 共 8 位） | `ac1c0271` = 172.28.2.113 |
| hour   | Unix epoch 起的小时序号                      | `498630`                  |
| seq    | 生成进程内该小时的递增序号                   | `30391`                   |

长度按 ≤ 1024 字节做防御性限制即可。

### 3.3 一次完整调用的头示例

业务应用（已接 CAT，根 id `my-app-0a5f2a10-498630-88`）→ ai-gateway → sensitive-app：

```text
# 1) 业务应用 → 网关（网关消费同样的头，契约对称）
HI-TRACE-ID:        my-app-0a5f2a10-498630-88
HI-SPAN-ID-PARENT:  my-app-0a5f2a10-498630-87
HI-SPAN-ID:         my-app-0a5f2a10-498630-89      # 为网关预分配 → 网关根事务用它作 messageId
traceparent:        00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01   # 可选
tracestate:         tenant=blue                      # 可选

# 2) 网关 → sensitive-app（本文关注的一跳）
HI-TRACE-ID:        my-app-0a5f2a10-498630-88       # 根不变
HI-SPAN-ID-PARENT:  my-app-0a5f2a10-498630-89       # 网关根事务的消息 id
HI-SPAN-ID:         fiber-ai-server-ac1c0271-498630-30391   # 为 sensitive-app 预分配
traceparent:        00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01   # 原样透传，网关不改写
tracestate:         tenant=blue                      # 原始调用方的 tracestate 透传（可选）
```

`HI-SPAN-ID` 是**接收方自己的消息 id**：调用方生成并预留给被调方，被调方必须用它（而不是
自己新生成一个）上报。CAT 正是靠"父树 RemoteCall 事件里的子 id = 子树的 messageId"完成
跨服务拼接。

两个常见形态：

- 上游没接 CAT（目前直连网关的 API 客户端多为此类）：网关自起新根，此时
  `HI-TRACE-ID` 与 `HI-SPAN-ID-PARENT` 相同（都是网关根事务 id），`HI-SPAN-ID` 为网关新生成；
- 网关 CAT 关闭：**不发任何头**。sensitive-app 按无头处理（见第 8 节）。

## 4. sensitive-app 侧要做什么

### 4.1 若已接入公司标准 CAT 埋点组件

公司统一的 CAT 接入（agent / starter / filter）通常已自动消费 `hi-trace-id` /
`hi-span-id-parent` / `hi-span-id` 并续接消息树——网关作为被调方消费的也是同一组头。验证
方法：发起一次经网关的请求，在 CAT 页面查看 sensitive-app 的树，若树根 messageId 等于该次
请求头里的 `hi-span-id` 值，即为已生效，**无需开发**。

### 4.2 手工对接（以开源 dianping CAT Java 客户端为例）

在 HTTP 入口最前面（早于一切业务埋点）续接上下文：

```java
// Servlet Filter（注册顺序最前）或等价的拦截点
MessageTree tree = Cat.getManager().getThreadLocalMessageTree();
String spanId   = request.getHeader("hi-span-id");
String parentId = request.getHeader("hi-span-id-parent");
String rootId   = request.getHeader("hi-trace-id");
if (spanId != null && !spanId.isEmpty()) {
    tree.setMessageId(spanId);
    if (parentId != null && !parentId.isEmpty()) {
        tree.setParentMessageId(parentId);
    }
    if (rootId != null && !rootId.isEmpty()) {
        tree.setRootMessageId(rootId);
    }
}
// 此后的 Cat.newTransaction(...) 自然挂在续接后的树上
Transaction t = Cat.newTransaction("URL", "/sensitive-app/api/v1/detect");
try {
    // ... 检测逻辑，内部子步骤照常用 newTransaction / logEvent 埋点 ...
    t.setStatus(Transaction.SUCCESS);
} catch (Exception e) {
    t.setStatus(e);
    throw e;
} finally {
    t.complete();
}
```

若使用的 CAT 客户端 API 名称不同（如 ContextManager / Tracer），按同等语义映射即可：
`messageId ← hi-span-id`、`parentMessageId ← hi-span-id-parent`、
`rootMessageId ← hi-trace-id`。

### 4.3 调用更下游时继续传播

sensitive-app 再调其它 HTTP 服务时，按同一规则向外注入：新生成一个**自己的 domain 前缀**
的子 id（作为下游的 `HI-SPAN-ID`），`HI-SPAN-ID-PARENT` 填自己当前消息 id，`HI-TRACE-ID`
保持整链不变，`traceparent`/`tracestate` 原样透传。这样链路可以继续向下延长。

## 5. 上报与环境要求

| 项       | 要求                                                                                                                                                       |
| -------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------- |
| CAT 集群 | 双方客户端必须上报到**同一 CAT 服务端集群**（网关侧为其 `CAT_ROUTER_ADDRESSES` 所配集群；sensitive-app 已接公司 CAT 平台的话通常天然满足，联调时确认一次） |
| domain   | 各自用本应用名（网关为 `fiber-ai-server`，消息 id 首段即 domain），不要共用                                                                                |
| 时钟     | 消息 id 中的小时序号与事务时间戳依赖机器时钟，NTP 正常即可                                                                                                 |
| 采样     | 两端独立采样会出现"只见父树 RemoteCall、查不到子树"，联调期建议对带 `hi-span-id` 头的请求全量上报                                                          |

## 6. 对接后的链路形态

CAT 页面按 root message id（`HI-TRACE-ID`）检索，一棵树看全链路：

```text
URL /v1/chat/completions:volces-glm5            [fiber-ai-server 域 · 网关根事务]
├─ LLM.Sensitive volces-glm5                    [敏感检测事务，网关计时]
│  ├─ RemoteCall fiber-ai-server-ac1c0271-498630-30391   ← 拼接点（发给检测服务的子 id）
│  │   └─ URL /sensitive-app/api/v1/detect      [sensitive-app 域 · 对接后续接]
│  │        ├─ （服务方内部子事务/事件：规则加载、匹配、…）
│  └─ LLM.SensitiveError <stage>                [仅失败时：parse/read_header/…]
├─ RateLimit.Check / RateLimit.Settle …         [分布式限流]
└─ LLM.Upstream …                               [Provider 调用]
     └─ RemoteCall … → 外部 LLM 厂商（不在 CAT 内，只有事件无子树）
```

对接前：`RemoteCall` 下是空的，只能看到网关侧"检测花了多久"；对接后可下钻到检测服务内部
每一步。检测失败（fail-open 放行）时，`LLM.SensitiveError` 事件名即失败阶段，配合子树可
定位是网络、超时还是服务内部错误。

## 7. 联调验证步骤

1. **注意窗口期**：网关双实例中 172.28.2.113 已带头发送，172.28.2.120 暂为旧版不发送；
   联调期间同一实例池里"部分请求带头、部分不带"属预期，正好同时验证两分支。
2. 触发一次经网关的请求（任一 `dry_run` 模型，如 `volces-glm5`；或等真实流量）。
3. 取 trace id：网关 HTTP 响应头 `HI-TRACE-ID`，或网关审计记录的 `request_id`（两者同值）。
4. CAT 页面用该 id 检索：应看到第 6 节的树（对接前子树为空）。
5. sensitive-app 对接后重跑：`RemoteCall` 事件下应出现 sensitive-app 域的检测事务，树根
   messageId 等于事件 data 里的子 id；点开可看服务内部耗时。
6. 回归：不带头的直连调用（如运维探测、网关外直测）行为不变、不报错。

## 8. 容错与边界（必须遵守）

- **头一律可选**：缺失（网关 CAT 关闭/降级、旧实例、直连）时新建自己的根，正常上报，
  **不得报错、不得改变业务行为**；
- 值不合预期（超长 > 1024 字节、明显非法）时丢弃并新建根，不要试图修复或解析；
- `traceparent`/`tracestate` 不识别就不解析，透传或忽略均可；
- 头只影响遥测归属，**不影响检测结论与请求处理**（网关侧同理：传播失败绝不 fail 检测）；
- 可选增强：检测响应头回显入站 `hi-trace-id`，便于双方对账排障（非必须）。

## 9. FAQ

**Q：我们在 CAT 里已经能看到自己应用的树，是不是不用做了？**
A：先按 4.1 验证。判据是"树根 messageId 是否等于请求头 `hi-span-id`"——相等说明已续接；
若是自己新生成的 id（与网关树对不上），说明未消费头，需按 4.2 接入。

**Q：为什么 `HI-SPAN-ID` 要用调用方给的值，而不是自己生成？**
A：这是 CAT 跨服务拼接的机制：父树的 `RemoteCall` 事件携带为子预分配的 id，子树以它作
messageId 上报，服务端才能把两棵树关联起来。自己生成会导致两棵树各自独立，页面上看不到
链路。

**Q：检测接口是无状态纯函数，记录这些头会不会有副作用？**
A：不会。头只进遥测上下文，与请求体字段（`request_id`/`texts`/`meta`）互不相干，也不改变
检测语义与响应契约。

**Q：联调时找谁配合？**
A：网关侧流量与 trace id 获取可找 ai-gateway 团队；CAT 服务端与采样策略找 CAT 平台侧确认。
