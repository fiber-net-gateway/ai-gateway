# 模型并发限流与 Provider VIP 独享 Key：Nacos 字段对接与联调说明

状态：**可供对接**。本文面向需要读写这两个字段的控制台与发布工具，只覆盖本次新增和
变更的字段，其余字段的要求不变（模型对象下的 `sensitive-filter` 不属于本次变更，另行
说明）。文中规则以 `ai-server` 的解析代码和测试为准，3.3、4.3 两张判定表已逐行用真实
解析器执行核对。

## 1. 文档信息

| 项目         | 内容                                                                                                              |
| ------------ | ----------------------------------------------------------------------------------------------------------------- |
| 适用对象     | 需要读写这两个字段的控制台、发布工具的开发与联调人员                                                              |
| 配置平面     | rnacos，固定分组 `LLM-SERVER`                                                                                     |
| 涉及 Data ID | `ploto.ai-llm.models`、`ploto.ai-llm.provider.<provider-name>`                                                    |
| 字段依据     | 数据面解析器 `native/ai-server/src/config/LlmConfigCodec.cpp` 及其测试                                            |
| 数据面版本   | 须为包含本次变更的 `ai-server`（本仓库提交 `962e0b3` 及之后）                                                     |
| 关联文档     | `provider-vip-key-design.md`（VIP 独享 Key 的完整设计）、`model-marketplace-design.md`                            |
| 参考实现     | `server/src/modules/model-marketplace/renderer.ts`（渲染）、`validation.ts` 与 `schemas.ts`（编辑态校验，同目录） |
| 编写日期     | 2026-12-15                                                                                                        |

## 2. 变更总览

本次没有新增 Data ID、分组或信封字段，只在两个已有的 Data ID 里各增加一个可选字段，并
收窄了一个已有字段的含义。两个新字段都不配置时，发布内容与此前逐字节相同，存量配置无需
修改。

| Data ID                                 | 变更                                            | 作用                             |
| --------------------------------------- | ----------------------------------------------- | -------------------------------- |
| `ploto.ai-llm.models`                   | 每个模型新增可选字段 `concurrency-limit`        | 限制单个用户在一个模型上的并发数 |
| `ploto.ai-llm.provider.<provider-name>` | 新增可选字段 `vip-key`；`api-tokens` 的含义收窄 | 让指定用户独占一部分上游 Key     |

对接时最需要留意的一点：解析器**只校验取值，不校验字段名是否认识**。字段名写错不会被
拒绝，只是功能不生效，详见 5.2。

## 3. 模型并发限流 `concurrency-limit`

### 3.1 JSON 结构

```json
{
  "version": 3,
  "data": [
    {
      "model-name": "gpt-4o",
      "providers": ["openai-prod"],
      "concurrency-limit": { "max-concurrency-per-user": 8 }
    }
  ]
}
```

`concurrency-limit` 位于每个模型对象内，与已有的 `rate-limit` 平级。

### 3.2 字段规则

| 字段         | 规范写法                                     | 接受的别名                               | 规则                                               |
| ------------ | -------------------------------------------- | ---------------------------------------- | -------------------------------------------------- |
| 并发限流配置 | `concurrency-limit`                          | `concurrencyLimit`                       | 可选。缺省或 `null` 表示不限并发；否则必须是对象   |
| 并发上限     | `concurrency-limit.max-concurrency-per-user` | `concurrencyLimit.maxConcurrencyPerUser` | 必填。JSON 整数，取值范围 1 到 9223372036854775807 |

### 3.3 取值判定

| 写法                                                       | 结果             | 日志中的 `error_code` |
| ---------------------------------------------------------- | ---------------- | --------------------- |
| 不写 `concurrency-limit`，或写 `"concurrency-limit": null` | 接受，不限并发   | 无                    |
| `{"max-concurrency-per-user": 8}`                          | 接受，并发上限 8 | 无                    |
| `{}`，或 `{"max-concurrency-per-user": null}`              | 拒绝             | `missing_field`       |
| `0` 或负数                                                 | 拒绝             | `invalid_field`       |
| 字符串 `"8"`、小数 `8.0`                                   | 拒绝             | `invalid_field`       |
| `9223372036854775808`（超出上限）                          | 拒绝             | `invalid_field`       |
| `concurrency-limit` 不是对象（例如直接写 `8`）             | 拒绝             | `invalid_field`       |

“拒绝”指整份 `ploto.ai-llm.models` 不被采纳：该 Data ID 里的所有模型都沿用上一份有效
配置，而不是只跳过出错的那一个。被拒的原因会出现在实例日志里（格式见 5.2），字段路径形如
`data[0].concurrency-limit.max-concurrency-per-user`。

### 3.4 生效语义

- 计数维度是「BT1 用户名 + 逻辑模型名」。同一用户在同一个模型上的在途请求数达到上限后，
  新请求立即被拒绝，不排队。
- 配额跨 `ai-server` 实例汇总。计数保存在集群分片的归属节点上，实例之间通过内部接口
  `/internal/llm/concurrency-limit/record` 和 `/internal/llm/concurrency-limit/sync` 同步。
- 请求结束后配额异步释放，紧随其后的同一用户请求可能短暂仍被拒绝。
- 检查过程出错（归属节点不可达、返回 507 等）时放行，不阻断流量，同时打印 WARN 日志
  `concurrency limit check failed open`。
- 与令牌限流（`rate-limit`）的先后：先做令牌限流，再做并发限流。两者都配置时，被令牌
  限流拒绝的请求不会占用并发配额。
- 没有配置该字段的模型，行为与此前一致。

超限时的响应（以 OpenAI chat completions 格式为例）：

```json
{
  "error": {
    "message": "concurrency limit exceeded for model: gpt-4o",
    "type": "rate_limit_error",
    "param": "model",
    "code": "concurrency_limit_exceeded"
  }
}
```

其他协议沿用各自的既有错误格式，状态码相同。

## 4. Provider VIP 独享 Key `vip-key`

### 4.1 JSON 结构

```json
{
  "version": 1,
  "data": {
    "provider": "openai-prod-ab12",
    "baseurl": "https://api.openai.com",
    "api-tokens": [{ "name": "shared-1", "token": "<上游 Key 明文>" }],
    "vip-key": [
      {
        "authed-user": "alice",
        "api-tokens": [
          { "name": "vip-alice-1", "token": "<上游 Key 明文>" },
          { "name": "vip-alice-2", "token": "<上游 Key 明文>" }
        ]
      },
      { "authed-user": "bob", "api-tokens": [{ "name": "vip-bob-1", "token": "<上游 Key 明文>" }] }
    ],
    "protocol": [
      { "type": "openai-chat-completions", "path": "/v1/chat/completions", "model": "gpt-4o" }
    ]
  }
}
```

### 4.2 字段规则

| 字段         | 规范写法                      | 接受的别名                   | 规则                                                               |
| ------------ | ----------------------------- | ---------------------------- | ------------------------------------------------------------------ |
| VIP 列表     | `data.vip-key`                | `data.vipKey`                | 可选。缺省、`null` 或 `[]` 均表示没有 VIP。注意是单数              |
| 用户名       | `data.vip-key[i].authed-user` | `data.vip-key[i].authedUser` | 必填。非空字符串，合法 UTF-8，不超过 64 字节，同一 Provider 内唯一 |
| 该用户的 Key | `data.vip-key[i].api-tokens`  | `data.vip-key[i].apiTokens`  | 必填。非空数组，每项为 `{ "name", "token" }`，两者都是非空字符串   |

补充两条：

- `authed-user` 是 BT1 令牌中的用户名，精确匹配，区分大小写。
- token 的 `name` 在整个 Provider 内唯一：共享池 `api-tokens` 与所有 VIP 条目的
  `api-tokens` 合在一起查重。`token` 明文不查重，两处使用相同的 Key 值是允许的。

### 4.3 取值判定

| 写法                                          | 结果 | 日志中的 `error_code`      |
| --------------------------------------------- | ---- | -------------------------- |
| 不写 `vip-key`，或写 `null`、`[]`             | 接受 | 无                         |
| 4.1 的结构                                    | 接受 | 无                         |
| `vip-key` 不是数组，或其中某一项不是对象      | 拒绝 | `invalid_field`            |
| `authed-user` 缺失                            | 拒绝 | `missing_field`            |
| `authed-user` 为空或超过 64 字节              | 拒绝 | `invalid_field`            |
| `authed-user` 不是合法 UTF-8                  | 拒绝 | `invalid_json`，见下方说明 |
| 两条 VIP 条目的 `authed-user` 相同            | 拒绝 | `duplicate_value`          |
| 某条目的 `api-tokens` 缺失                    | 拒绝 | `missing_field`            |
| 某条目的 `api-tokens` 为 `[]`                 | 拒绝 | `invalid_field`            |
| token 的 `name` 或 `token` 缺失               | 拒绝 | `missing_field`            |
| token 的 `name` 或 `token` 为空               | 拒绝 | `invalid_field`            |
| token 的 `name` 与共享池或其他 VIP 用户的重名 | 拒绝 | `duplicate_value`          |

“拒绝”同样指整份 Provider Data ID 不被采纳，实例沿用该 Provider 上一份有效配置。被拒时
的字段路径以 `data.vip-key` 开头，例如 `data.vip-key[0].api-tokens[1].name`。唯一的例外是
非法 UTF-8：它在 JSON 解析阶段就被拒绝，日志里没有字段路径。

### 4.4 选池规则

| 请求用户          | Provider 配置              | 使用的 Key                             |
| ----------------- | -------------------------- | -------------------------------------- |
| 在 `vip-key` 中   | 任意                       | 仅该用户自己的 `api-tokens`            |
| 不在 `vip-key` 中 | 共享池 `api-tokens` 非空   | 共享池 `api-tokens`                    |
| 不在 `vip-key` 中 | 共享池为空，`vip-key` 非空 | 无可用 Key，该 Provider 对此用户不可用 |
| 任意              | 两者都为空                 | 无凭据直连，与此前行为一致             |

- VIP 用户的 Key 全部冷却或不可用时，**不会**退回该 Provider 的共享池。模型绑定了多个
  Provider 或备用 Provider 时，按既有策略切到其他 Provider；都不可用则返回 503。
- 本次的变化在后两行：只有两者都为空才是无凭据直连，此前只看 `api-tokens` 是否为空；
  共享池为空而 `vip-key` 非空的 Provider 对普通用户不可用，这是新增的判定。

无可用 Key 时的响应（以 OpenAI chat completions 格式为例，`message` 为网关内部说明）：

```json
{
  "error": {
    "message": "…",
    "type": "server_error",
    "param": "model",
    "code": "provider_token_unavailable"
  }
}
```

## 5. 对接要求

### 5.1 只输出规范写法

解析器同时接受 kebab-case 和 camelCase 两种别名，是为了兼容存量内容。控制台输出时只写
规范写法一种。两个别名同时出现时，JSON 里靠后的那个生效。

### 5.2 字段名写错不会被拒绝

解析器只按名字读取它认识的字段，其余键一律忽略，信封层也是这样。把 `vip-key` 写成
`vip-keys`，或把 `max-concurrency-per-user` 写成别的名字，配置都会被接受，但功能不会
生效，日志里也没有任何提示。这种错误只能靠真实请求的行为发现。

反过来，取值不合法时整份 Data ID 被拒绝，实例沿用上一份有效配置，并打印一行日志，关键
字为 `LLM config update rejected`，同一行带有 `data_id`、`error_code`、`field`、
`reason`。3.3、4.3 两张表里的 `error_code` 就是这一行里的取值。服务已就绪时是 WARN；实例
启动阶段首次加载失败时是 ERROR，并按启动策略中止启动或等待更新。

### 5.3 输出顺序固定

`api-tokens` 按 `name` 升序，`vip-key` 按 `authed-user` 升序，每条 VIP 内部按 `name`
升序。数据面的行为不依赖顺序（会自行排序），固定顺序只是为了让同一份配置的 MD5 稳定，
避免每次发布内容都发生变化。

### 5.4 密钥处理

`token` 是上游 Key 的明文，敏感级别与已有的 `api-tokens[].token` 相同：只写不读，不回显、
不写日志、不进审计事件。数据面的审计记录里只出现 token 的 `name`，不会出现明文。

### 5.5 建议的编辑态校验

以下限制数据面不强制，是参考控制台为了防止误操作在保存前做的，可按需采用：

- Provider 为无凭据模式时，不允许配置 VIP。
- 一把上游 Key 最多分配给一位 VIP 用户。
- 每个 Provider 最多 100 个 VIP 条目，每条 1 到 100 把 Key。
- VIP 用户从已有用户中选择，避免手输用户名拼写错误。

### 5.6 发布成功不等于生效

rnacos 写入成功只说明内容已发布。每个 `ai-server` 实例是否接受并生效，需要逐实例确认：
日志里没有针对该 MD5 的 `LLM config update rejected`，并且用真实请求验证行为（见第 6
节）。

## 6. 联调

### 6.1 前置条件

- 参与联调的 `ai-server` 实例都运行包含本次变更的版本。旧版本的行为见第 7 节。
- 准备两个 BT1 用户，例如 `alice`（配为 VIP）和 `bob`（普通用户），并且都在模型的允许
  用户组里。
- Provider 指向一个 mock 上游，它能观察请求的 `Authorization` 头，并能按要求挂起或返回
  429。
- 多实例联调并发限流时，实例之间要能访问彼此的内部接口。这些接口与 LLM 流量共用同一个
  监听端口，没有鉴权。

### 6.2 并发限流用例

配置：模型 `m` 设置 `"concurrency-limit": {"max-concurrency-per-user": 1}`，mock 上游对
第一个请求保持挂起。

| 步骤 | 请求                       | 预期                                                           |
| ---- | -------------------------- | -------------------------------------------------------------- |
| 1    | `alice` 请求 `m`，上游挂起 | 请求保持进行中                                                 |
| 2    | `alice` 再请求一次 `m`     | HTTP 429，`code` 为 `concurrency_limit_exceeded`               |
| 3    | `bob` 请求 `m`             | 正常转发，配额按用户隔离                                       |
| 4    | 放行步骤 1 的请求          | 步骤 1 正常返回；稍后 `alice` 再次请求恢复正常                 |
| 5    | 模拟归属节点不可达（可选） | 请求仍正常转发，日志出现 `concurrency limit check failed open` |

补充两点：

- 多实例联调时，把步骤 1 和步骤 2 分别发到不同实例，结果应相同。
- 如果同时配置了 `rate-limit` 且令牌额度已耗尽，返回的是 `token_rate_limit_exceeded`，
  不会走到并发检查。

### 6.3 VIP 用例

配置：Provider 的共享池有一把 Key，`alice` 有一把 VIP Key，模型 `m` 绑定该 Provider。

| 步骤 | 请求                                              | 上游收到的 `Authorization`  | 预期                                        |
| ---- | ------------------------------------------------- | --------------------------- | ------------------------------------------- |
| 1    | `alice` 请求 `m`                                  | `Bearer <alice 的 VIP Key>` | 200                                         |
| 2    | `bob` 请求 `m`                                    | `Bearer <共享池 Key>`       | 200                                         |
| 3    | `alice` 请求 `m`，mock 上游返回 429               | `Bearer <alice 的 VIP Key>` | 透传 429，该 VIP Key 进入冷却               |
| 4    | 冷却期内 `alice` 再请求 `m`                       | 无上游请求                  | 503，`code` 为 `provider_token_unavailable` |
| 5    | 冷却期内 `bob` 请求 `m`                           | `Bearer <共享池 Key>`       | 200，共享池不受影响                         |
| 6    | 共享池清空、只保留 `alice` 的 VIP，`bob` 请求 `m` | 无上游请求                  | 503，`provider_token_unavailable`           |

步骤 3 的冷却按单把 Key 计算：上游返回 429 时默认 30 秒（带 `Retry-After` 时按该值），
返回 401 或 403 时为 5 分钟。

错误响应在不同协议下的字段：

| 场景       | HTTP | `code`                       | OpenAI 格式下的 `type` |
| ---------- | ---- | ---------------------------- | ---------------------- |
| 并发超限   | 429  | `concurrency_limit_exceeded` | `rate_limit_error`     |
| 无可用 Key | 503  | `provider_token_unavailable` | `server_error`         |

Anthropic 协议的响应体只有 `type` 和 `message`，没有 `code`。

### 6.4 可观测点

| 观测点                     | 内容                                                                                            |
| -------------------------- | ----------------------------------------------------------------------------------------------- |
| 上游收到的 `Authorization` | 最直接的选池证据                                                                                |
| 审计记录的 `attempts_json` | 每次上游尝试含 `token_name` 和 `vip_token`（`true` 或 `false`），不含明文                       |
| CAT `LLM.Provider` 事务    | Data 含 `token_name=…` 和 `vip_token=true` 或 `false`                                           |
| CAT 消息树                 | 并发检查记为 `ConcurrencyLimit.Record`，名称为 `local`、`remote` 或 `unavailable`               |
| `ai-server` 日志           | 配置被拒：`LLM config update rejected`；并发检查失败放行：`concurrency limit check failed open` |

并发限流没有专用的 Prometheus 指标。

### 6.5 常见问题

| 现象                                                  | 原因                                                                 | 处理                                       |
| ----------------------------------------------------- | -------------------------------------------------------------------- | ------------------------------------------ |
| 配置发布成功，但不生效，日志也没有报错                | 字段名拼写不对，被当作未知字段忽略                                   | 对照第 3、4 节的规范写法                   |
| 日志出现 `LLM config update rejected`，行为停在旧配置 | 取值不合法，整份 Data ID 被拒                                        | 按日志里的 `field` 和 `reason` 修正后重发  |
| 请求返回 503 `provider_token_unavailable`             | 该用户的可用 Key 都在冷却中；或 Provider 只配了 VIP 而该用户不在其中 | 等待冷却结束，或核对共享池与 `authed-user` |
| 普通用户能用 VIP 用户的 Key                           | 这把 Key 同时出现在共享池 `api-tokens` 里                            | 输出时把 VIP Key 从 `api-tokens` 中剔除    |
| 并发上限不生效或计数偏少                              | 部分实例未升级，或实例间内部接口不通                                 | 确认全部实例版本，检查内部接口连通性       |

## 7. 兼容与上线顺序

1. 先升级全部 `ai-server` 实例，再由控制台发布带新字段的数据。
2. 旧版本 `ai-server` 不认识这两个字段，会直接忽略：
   - `concurrency-limit` 不生效，但不影响流量。
   - 带 `vip-key` 的 Provider，只要共享池 `api-tokens` 不为空就是安全的，VIP Key 不会
     分给普通用户。
   - **共享池为空、`vip-key` 非空的 Provider 不能发给旧版本。**旧版本会把空的
     `api-tokens` 当作无凭据直连，发出不带鉴权头的请求。
3. 新旧实例并存期间，并发限流不可靠：未升级实例的在途请求不计数，配额的归属节点是旧
   实例时检查会失败并放行。

## 8. 参考实现位置

| 内容                                   | 位置                                                                                                   |
| -------------------------------------- | ------------------------------------------------------------------------------------------------------ |
| 数据面解析与校验                       | `native/ai-server/src/config/LlmConfigCodec.cpp`                                                       |
| 数据面选池                             | `native/ai-server/src/provider/ExecutionPlan.cpp`、`native/ai-server/src/config/LlmConfigSnapshot.cpp` |
| 数据面并发限流                         | `native/ai-server/src/server/LlmRequestHandler.cpp`、`native/ai-server/src/limit/ConcurrencyLimit*`    |
| 控制面渲染（互斥分流、排序、省略空值） | `server/src/modules/model-marketplace/renderer.ts`                                                     |
| 控制面编辑态校验                       | `server/src/modules/model-marketplace/validation.ts`、`schemas.ts`（同目录）                           |
| 解析规则测试                           | `native/ai-server/tests/LlmConfigCodecTest.cpp`                                                        |
| 6.2 对应的自动化用例                   | `native/ai-server/tests/ConcurrencyLimitTest.cpp`                                                      |
| 6.3 对应的自动化用例                   | `native/ai-server/tests/LlmProxyIntegrationTest.cpp`、`native/ai-server/tests/LlmRoutingTest.cpp`      |
