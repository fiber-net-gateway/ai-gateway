# 提示词敏感信息过滤设计（外置检测服务 + 按模型拦截）

状态：设计稿（待评审，开放问题见第 13 节）

## 1. 背景与目标

ai-gateway 作为企业 LLM 流量的数据面，请求提示词中可能携带手机号、身份证号、内部
机密等敏感信息。本需求在请求进入 Provider 之前对提示词做敏感信息检测，命中时按模型
配置拦截请求。

检测能力**不在数据面内实现**：敏感信息检测服务已由另一个团队实现并独立部署，数据面
通过 nacos 服务发现获取检测服务实例地址，以 HTTP 调用方式使用其检测能力。

本设计与既有工作的关系：

| 既有工作                                                        | 关系                                                                                                                                                                                |
| --------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `native/ai-server/docs/pii-detection.md`（进程内 PII 检测原型） | 该原型的"集成路线图"被本设计取代：检测规则外置到独立服务，进程内 PiiDetector/Regex 原型继续保持不挂接状态，不在本需求范围内                                                         |
| `feat/guard-prompt-injection` 分支（guard 提示词注入）          | 复用其"models 增加逐模型可选字段、快照构建期编译进 CompiledModelRoute"的模式。两者若同时上线，敏感检测必须扫描**原始请求体**（guard 注入发生在 rewrite 阶段，晚于检测点），互不干扰 |

### 目标

1. `ploto.ai-llm.models` 每个模型条目新增可选字段 `sensitive-filter`，取值
   `disable` / `dry_run` / `block`，缺省（字段不存在、`null` 或空串）等价于 `disable`。
2. `dry_run`：调用检测服务并记录结果，请求照常转发（用于上线前观察误报率）。
3. `block`：检测命中敏感信息时拦截请求，返回稳定错误码，不产生 Provider 流量。
4. 检测服务实例通过 nacos 命名服务发现，服务名 `sensitive-app.app`，实例变化时无需
   重启网关。

### 非目标

- 不检测 Provider **响应**内容（流式响应的增量检测单独立项）。
- 网关 v1 不做掩码/替换/还原（LiteLLM 式 pii_tokens 方案已知有泄露风险，见
  pii-detection.md 第 1 节，不采纳；接口已预留 `offset`/`length`/`replace`，供后续
  阶段或其他消费方，见接口文档）。
- 不做按用户组/按用户的差异化策略（只有逐模型开关）。
- 不在数据面内置检测规则（无正则、无 NER）。
- 控制面 UI 不在本期（见第 11 节分期）。

## 2. 总体流程

检测点位于**模型授权之后、分布式限频之前**（与 guard 的 Invalid 校验位置一致：被拦
截的请求不消耗限频 ticket，也不给限频集群增加负载）：

```text
BT1 认证 → POST/Content-Type 检查 → 读取请求体 → JSON 解析(ParsedLlmBody)
    → 模型授权(authorize_model, 取得 sensitive-filter 模式)
    → 【本设计】敏感信息检测
    │    disable            : 跳过，零开销
    │    dry_run/block      : 提取提示词文本 → 调用检测服务(异步, 不阻塞 EventLoop)
    │                           命中: dry_run 放行并记录 / block 拦截返回 400
    │                           出错/无实例/超限: 放行(不拦截), 仅记 outcome 指标/审计
    → 分布式限频 check(仅放行路径到达)
    → 执行计划/Provider 尝试循环(rewrite、重试均不再检测)
```

关键位置约束：

- 每个请求**至多调用一次**检测服务，与 Provider 重试次数无关。
- 检测作用于**原始请求体**提取的文本，先于任何 rewrite（模型名改写、stream 改写、
  guard 注入），因此检测对象是用户真实输入。
- Prompt 亲和摘要、路由 key、审计的请求体记录均不受影响。

## 3. 配置定义（normative）

### 3.1 字段规格

`ploto.ai-llm.models`（组 `LLM-SERVER`）的模型条目新增可选成员：

```json
{
  "model-name": "Qwen3-8B-Rew",
  "providers": ["test-local-provider_Qwen3-8B-Rew"],
  "allow-user-groups": ["Qwen3-8B-Rew-users"],
  "sensitive-filter": "dry_run"
}
```

| 项       | 规格                                                                                                                      |
| -------- | ------------------------------------------------------------------------------------------------------------------------- |
| 字段名   | `sensitive-filter`（规范拼写，kebab-case，与 `rate-limit` 等同级字段一致；codec 另接受 camelCase 别名 `sensitiveFilter`） |
| 类型     | JSON string，或 absent / `null`                                                                                           |
| 合法值   | `disable`、`dry_run`、`block`                                                                                             |
| 缺省语义 | 字段不存在、`null`、空串 `""` 均等价于 `disable`                                                                          |
| 非法值   | 其他任何字符串视为 models 内容校验失败（见 3.2），不是静默降级                                                            |

三种模式的语义：

| 模式      | 调用检测服务 | 命中敏感信息                    | 未命中           | 检测出错/无实例/超出文本上限      |
| --------- | ------------ | ------------------------------- | ---------------- | --------------------------------- |
| `disable` | 否           | —（放行）                       | —（放行）        | —（放行）                         |
| `dry_run` | 是           | **放行**，审计/指标记录命中     | 放行，记录未命中 | 放行，记录错误                    |
| `block`   | 是           | **拦截**，返回 400（见第 7 节） | 放行，记录未命中 | 放行并记录错误（固定，见第 8 节） |

### 3.2 三阶段校验（遵循仓库配置纪律）

1. **字段级**：codec（`LlmConfigCodec`）解析 `sensitive-filter` 时校验枚举值。非法值
   使整个 models Data ID 本次内容校验失败：保留上一份快照，状态 WaitForUpdate，记
   WARN 与指标（与 guard 对"损坏内容"的处理一致）。不存在重复定义问题——codec 的
   DuplicateField 检测已覆盖。
2. **资源关系级**：无跨 Data ID 引用（比 guard 简单，不存在"引用了不存在的变体"）。
   检测服务地址来自命名服务而非配置，因此**缺失检测服务实例不使模型 Invalid**，
   也不影响启动与就绪。
3. **整体依赖图**：发布顺序不变（本字段随 models Data ID 发布，无新增 Data ID）。

### 3.3 快照编译

与 guard 相同的模式：快照构建期把字符串编译为紧凑枚举，请求路径只读一个字节字段，
不做字符串比较：

```cpp
enum class SensitiveFilterMode : std::uint8_t { Disable, DryRun, Block };

struct ModelDefinition {          // codec 解析产物
    ...
    SensitiveFilterMode sensitive_filter = SensitiveFilterMode::Disable;
};

struct CompiledModelRoute {       // 快照编译产物，请求路径只读
    ...
    SensitiveFilterMode sensitive_filter = SensitiveFilterMode::Disable;
};
```

三态纪律：MySQL 草稿 → rnacos 发布 → 实例激活（快照交换）依旧成立；rnacos 写入成功
不代表已激活，激活证据沿用现有机制，本设计不新增激活语义。

## 4. 检测服务发现

### 4.1 订阅

沿用审计投递（console API）的命名服务订阅模式（`AiServerRuntime` 中
`naming_service_->subscribe(...)` → `LlmAuditHttpSender::update_endpoints`）：

| 项       | 值                                                                                                      |
| -------- | ------------------------------------------------------------------------------------------------------- |
| 服务名   | `sensitive-app.app`（ai-server.env 配置键 `SENSITIVE_APP_SERVICE` 可覆盖）                              |
| 分组     | `DEFAULT_GROUP`（已确认；配置键 `SENSITIVE_APP_GROUP` 可覆盖）                                          |
| 集群     | 不区分 cluster：订阅不带 cluster 过滤，全部实例进入同一选择池（已确认）                                 |
| 订阅时机 | 与审计订阅同阶段：nacos 命名服务启动成功后订阅；订阅失败记 WARN 并周期性重试，不阻断启动                |
| 实例过滤 | 与审计投递一致：`healthy && enabled && weight > 0 && port != 0 && ip 为 IP 字面量`（忽略 cluster_name） |

### 4.2 实例视图与选择

- 订阅回调在 nacos 线程触发，端点表经互斥锁交换为新向量（与审计 sender 相同的
  copy-and-swap），各 worker 读快照。
- 实例选择用**平滑加权轮询（SWRR，nginx smooth weighted round-robin）**，尊重
  nacos `ServiceInstance.weight`（double，默认 1.0，量化取整），全实例轮询。fiber
  库（pin 7b4268cb）的 nacos 模块是纯订阅层、**不含选择算法**，ai-server 现有的
  `WeightedRendezvous` 是按 key 亲和的 HRW、与无亲和的整池轮询不匹配，故选择器落在
  `native/ai-server/src/discovery/SmoothWeightedRoundRobin.h`（模板 + Impl 头，与
  WeightedRendezvous 并列；已就位并通过实例化冒烟）。能力：权重量化/GCD 归一/总量封
  顶、`selection_token` 跨端点表更新保留 SWRR 进度与失败状态、排除集（`excluded_
selection_tokens`）、外部可用性谓词。
- **实例级熔断**：`Options::max_fails`（检测调用建议 3）/`fail_timeout`（建议 30000ms）
  ——连续失败达阈值的实例被 eject 一个 fail_timeout 周期，期间被跳过且失败时自适应
  effective_weight 降权；坏实例不再吃超时预算，检测服务单实例故障不放大为每请求超
  时。
- 端点表为空（服务下线/全部不健康）或全部实例熔断中：不发起调用，直接放行，
  指标 `outcome="no_endpoint"`；熔断到期后由后续请求自然探测恢复。**就绪
  （readiness）不受影响**——就绪只证明配置快照与限频成员就绪，不包含第三方检测
  服务可用性。

## 5. 检测服务调用契约

完整接口契约见 **`docs/sensitive-app-detect-api.md`**（v1 草案，网关侧提案，待
sensitive-app 团队评审后固化；2026-11-19 已对 daily-p2 实例完成直连联调，实测差异
在该文档内标注）。要点：

- `POST /sensitive-app/api/v1/detect`（应用带 `/sensitive-app` 上下文前缀，实测
  确认），HTTP/1.1，UTF-8 JSON，纯函数无状态；每请求至多
  一次调用，网关不重试。
- 请求：`texts`（从请求体提取的文本片段数组，≤1024 段、Σ≤1 MiB）+ 可选
  `request_id`（复用审计关联 id，跨服务对账）+ 可选 `meta` 上下文容器（v1 含
  `user`（BT1 认证主体）与 `user_agent`（原请求头，净化截断）；判定只由 `texts`
  决定）。不转发原始 JSON 请求体。
- 响应：`sensitive`（权威布尔判定）+ 稀疏 `hits[]`（每个元素是一个命中 span：
  `index` + `offset`/`length`（段内 UTF-8 字节坐标）+ `labels` + 可选 `score` +
  可选 `replace` 脱敏替换建议）+ 可选 `rule_version`。**响应不回显命中的原文子串**。
- 超 1 MiB **不截断、不调用**（截断会让 block 模式失去保证），直接放行并记
  `outcome="oversize"`。
- 标签按不透明字符串处理，审计/指标侧基数封顶；不回传给终端用户。

调用约束：

- 经由 worker 异步 HTTP 客户端（与 Provider 调用同族的 co_await 模型；**连接取自 Provider 的进程唯一 HTTP/1 连接池**，按 ip:port 分组复用），**绝不允许
  阻塞 EventLoop**（AGENTS.md 红线）。
- 超时预算：连接 1s、总预算 2s（可配置）。超时计入失败语义，不重试（对延迟敏感的
  前置检查，重试会放大故障）。
- 检测服务响应视为**不可信输入**：有界解析，响应体 64 KiB 封顶，解析失败走失败语
  义。
- 检测服务的请求与响应体**不写日志、不进审计**（审计只记判定与标签，见第 9 节）。

## 6. 提示词文本提取

`ParsedLlmBody::parse` 之后已持有原始 body 与全部 token 偏移，按协议提取用户文本，
不二次解析：

| 协议                   | 提取范围                                                                        |
| ---------------------- | ------------------------------------------------------------------------------- |
| OpenAI ChatCompletions | `messages[*].content` 的字符串与 `content[*].text`（多模态文本块）              |
| Anthropic Messages     | `system`（字符串或文本块）+ `messages[*].content` 文本块                        |
| OpenAI Responses       | `instructions` + `input[*]` 中的文本项（`input_text` 内容等）                   |
| OpenAI Embedding       | `input` 文本（数组则每元素一段；已确认纳入，控制台对 Embedding 模型同样可配置） |

实现约束：片段视图复用请求体缓冲（`string_view` + arena），仅在序列化检测载荷时发生
一次拷贝；不新建每请求 `std::function`/共享所有权（热路径纪律）。

## 7. 拦截响应（normative）

block 模式命中时，走现有协议感知错误通道（OpenAI 信封 / Anthropic 信封由
`send_error` 机制自动选择）：

| 项          | 值                                                                                                                |
| ----------- | ----------------------------------------------------------------------------------------------------------------- |
| HTTP 状态码 | `400`（与既有 `invalid_request_error` 族一致；403 备选见开放问题 13.5）                                           |
| `code`      | `sensitive_information_detected`（仅 OpenAI 族信封携带 `code` 字段；Anthropic 信封按协议只有 `type` + `message`） |
| `type`      | OpenAI 信封 `invalid_request_error`；Anthropic 信封 `invalid_request_error`                                       |
| `message`   | 固定通用文案（`"request blocked by sensitive information filter"`）                                               |
| 响应体内容  | **不回显**命中文本、不回显标签、不回显片段位置——检测结果细节只进审计与指标                                        |

请求/响应两侧行为：

- 拦截发生在任何 Provider 尝试之前：不产生 Provider 流量、不消耗限频 ticket、不产生
  Provider 尝试审计段。
- SSE 请求（`stream: true`）同样在建立流之前拦截，按非流式错误返回（此时尚未向客户
  端写出任何字节，无需终端错误事件）。
- dry_run 命中时请求与响应链路完全不变。

## 8. 失败语义（固定放行）

**已确认（2026-11-13）：检测失败一律不拦截、不再有失败处理流程**——调用失败等同
于本次未检测，请求照常转发；是否检测只取决于 models 的 `sensitive-filter` 配置，
没有任何环境变量可以全局强制开关或收紧失败行为。

| 场景                          | 行为                                          |
| ----------------------------- | --------------------------------------------- |
| 检测服务超时 / 连接失败 / 5xx | 放行 + `outcome="error"` 指标 + 审计标记      |
| 响应不可解析 / 4xx            | 放行 + `outcome="error"` 指标 + 审计标记      |
| 端点表为空 / 全部实例熔断中   | 不发起调用，放行 + `outcome="no_endpoint"`    |
| 文本超出上限                  | 不调用（不截断），放行 + `outcome="oversize"` |

- 不存在 `sensitive_filter_unavailable` 之类的错误响应路径：`block` 只在**明确的
  正向命中**（`sensitive=true`）时拦截。
- 指标/审计仍记录失败原因（`outcome` 枚举），把"检测服务静默失效"暴露给值班告警，
  但不影响业务链路。
- **实例级熔断保留**（SWRR 选择器自带，见 4.2）：连续失败 N 次（建议 3）的实例被
  eject 一个 fail_timeout 周期（建议 30000ms），坏实例不再接收调用、不消耗 2s 超时
  预算。全部实例被 eject 时选择器返回无可用实例 → 不调用、直接放行
  （`outcome="no_endpoint"`）；ejection 到期后由后续请求自然探测恢复。这是连接效率
  机制，不是拦截语义的一部分。

## 9. 可观测性

指标（`AiServerMetrics`，命名沿用 `ai_server_` 前缀惯例）：

| 指标                                         | 类型                                | 标签                          | 说明                                                                                                                         |
| -------------------------------------------- | ----------------------------------- | ----------------------------- | ---------------------------------------------------------------------------------------------------------------------------- |
| `ai_server_sensitive_filter_total`           | counter                             | `protocol`、`mode`、`outcome` | outcome ∈ `allowed` / `blocked` / `error` / `no_endpoint` / `oversize`（disable 的模型不计数）                               |
| `ai_server_sensitive_filter_model_total`     | counter（动态 LRU 序列，容量 1024） | `model`、`mode`、`outcome`    | 同一 outcome 的按模型拆分；容量压力下丢弃时上面的 protocol 聚合仍然精确（丢弃可见于 `ai_server_metrics_dynamic_*` 诊断指标） |
| `ai_server_sensitive_filter_latency_seconds` | histogram                           | `protocol`                    | 检测调用端到端耗时（含超时样本；未发起调用不计入）                                                                           |
| `ai_server_sensitive_filter_endpoints`       | gauge                               | —                             | 当前健康端点数                                                                                                               |

CAT（与 `LLM.Provider` 事务同模式，挂在请求根事务下）：

- 事务 type `LLM.Sensitive`，name 为**逻辑模型名**（如 `volces-glm5`）。
- data 字段（空格分隔 `k=v`）：`mode`、`outcome`、`hits`、`labels`（逗号连接）、
  `rule_version`、`endpoint`（本次选中的检测实例 `ip:port`，IPv6 带`[]`；未选到实例为空）、
  `detect_us`；与审计同纪律——**绝不携带命中文本、坐标、replace 值**。
- 出站检测调用携带 CAT 链路传播头（与 provider、限流内部调用同模式）：`HI-TRACE-ID`（请求根
  message id）、`HI-SPAN-ID-PARENT`（根事务 message id）、`HI-SPAN-ID`（每次调用新分配的远端
  message id）及透传的 `tracestate`；`LLM.Sensitive` 事务内同时记录一条携带该 id 的
  `RemoteCall` event。传播为尽力而为：失败或无 CAT 时不带头，检测照常进行。
- 状态：`allowed`/`blocked` 为 Success（block 是检测成功的正向判定）；`error`/
  `no_endpoint`/`oversize` 为 Fail。时长为检测调用端到端耗时（未发起调用为 0）。
- 失败时事务内附一个 type `LLM.SensitiveError` 的 event（镜像 `LLM.UpstreamError`），
  event name 为失败阶段：`extract`（请求侧文本抽取失败）/ `no_endpoint` / `oversize`
  （发送前超限）/ `alloc` / `pool` / `connect` / `send_header` / `write_body` /
  `read_header` / `status` / `read_body` / `parse`；event data 携带 `endpoint`、
  `io_error`（IoErr 词表，有才写）、`status`（阶段为 status 时的 HTTP 码），状态 Error。

审计（`LlmRequestAudit` 新增可选嵌套对象 `sensitive_filter`，schema_version 保持 6 的
增量字段，无原文；disable 模式不写该对象）：

| 字段                            | 说明                                                         |
| ------------------------------- | ------------------------------------------------------------ |
| `sensitive_filter.mode`         | 生效模式（`dry_run` / `block`）                              |
| `sensitive_filter.outcome`      | 与指标 outcome 同枚举                                        |
| `sensitive_filter.hits`         | 命中 span 计数（v1 不存坐标与 `replace` 值）                 |
| `sensitive_filter.rule_version` | 检测服务返回的规则版本（缺失为 null）                        |
| `sensitive_filter.labels`       | 检测服务返回的标签摘要（仅标签名，**绝不包含命中文本片段**） |

Grafana 面板已提交至 `native/ai-server/docs/grafana/ai-server-business-dashboard.json`：
端点数、检测调用速率、全局拦截率、检测失败占比四个 stat，按模型（含模式）的判定速
率与拦截率、检测延迟 P50/P99、失败 outcome 拆分四个时序面板。

## 10. 安全与合规考量

- 检测服务收到**全量提示词文本**与用户名/UA 元数据，成为敏感数据的一个处理点：
  只应经内网可达；其端点
  无终端用户认证契约时，必须按 AGENTS.md 对内部端点的要求做监听隔离（绑定/防火墙/
  sidecar）。若检测服务支持认证，网关侧携带凭据（环境变量注入，不落日志）。
- 网关侧不记录检测载荷；审计仅存判定与标签；终端用户响应不泄露检测细节。
- BT1 密钥、Provider token 与本功能无交互；检测调用不携带网关自身的任何凭据材料
  （除非对齐后检测服务要求，届时凭据独立于 Provider token）。

## 11. 控制面改动（Phase 2）

| 项              | 内容                                                                                                                       |
| --------------- | -------------------------------------------------------------------------------------------------------------------------- |
| 模型草稿 schema | `sensitiveFilter?: 'disable' \| 'dry_run' \| 'block'`（可选，缺省 disable）                                                |
| renderer        | 值为 disable 时**省略字段**（保持发布内容最小、向后兼容旧网关）；dry_run/block 显式输出                                    |
| 校验            | 草稿保存与发布前字段级校验，稳定错误码 + 字段路径（`models[i].sensitive-filter`）                                          |
| UI              | 模型编辑表单增加三态选择（关闭/演练/拦截），**Embedding 模型同样可配置**，非仅颜色区分，键盘可达；发布对比 diff 展示该字段 |
| 发布/回滚       | 无新增 Data ID，无发布顺序变化；回滚沿用历史内容重建                                                                       |

数据面先行：字段由 rnacos 直接写入即可生效（手动配置或 API），控制面 UI 后补。

## 12. 测试计划

- **单元测试**（GoogleTest，`native/ai-server/tests/`，注册进 CMakeLists）：
  - codec：缺省/null/空串/三合法值/非法值矩阵；非法值拒收整个 models 内容。
  - 快照编译：模式写入 CompiledModelRoute。
  - 文本提取：四种协议的正/负例（多模态 content、system 块、Responses input 项）。
  - 端点表：ServiceInfo 回调的实例过滤、空表。
  - SWRR 选择器：等权交错序列、加权分布（如 5:1:1）、权重变更与端点表交换后状态重
    置、实例熔断 eject/到期恢复。
- **环回集成**：本地确定性 fake 检测服务（loopback HTTP），覆盖：
  - dry_run 命中放行、block 命中 400（四种协议的信封）、未命中放行；
  - 超时/5xx/坏响应/4xx/空端点表/全部熔断 → 一律放行且 `outcome` 正确（无任何
    拦截路径）；
  - 实例级熔断进入/恢复；全部 eject 后不发起调用（no_endpoint）且到期自然恢复；
  - 拦截不消耗限频 ticket（限频计数断言）；
  - 审计字段存在且不含原文。
- 测试不得依赖真实 nacos/检测服务；ServiceInfo 用本地构造对象注入。
- 回归矩阵：`npm run test:native`（FILE 与 HTTP 两种审计编译变体）。

## 13. 开放问题（需确认后方可实现）

已确认（2026-11-13）：

- nacos 分组 `DEFAULT_GROUP`；不区分 cluster，全部实例整池轮询。
- 请求经 `meta` 携带 `user` 与 `user_agent`；判定仍只由文本决定，不传模型名。
- **检测失败固定放行**：不拦截、无 fail-closed 模式与环境变量开关（第 8 节）。
- **是否检测只取决于 models 的 `sensitive-filter` 配置**，无全局开关。
- **Embedding 纳入检测**：控制台对 Embedding 模型同样可配置该字段。
- **拦截状态码 400**（`sensitive_information_detected`，invalid_request_error 族）。

1. **检测服务契约**：v1 草案已成文 `docs/sensitive-app-detect-api.md`（网关侧提
   案），待 sensitive-app 团队评审确认——重点：端点路径、认证方式、实现形态与 P99、
   文本上限、label 枚举、容量数字（该文档第 11 节确认项清单）。

## 14. 上线计划

1. **Phase 1（数据面）**：字段解析 + 快照编译 + 服务发现 + 检测调用 + 三模式 + 失败
   语义 + 指标/审计 + 测试矩阵。
2. **试点**：选一个非关键模型开 `dry_run`，观察 1–2 周：命中率、误报反馈、检测延迟
   P99、错误率。
3. **放开**：试点模型切 `block`；其余模型按业务方申请逐个开启。
4. **Phase 2（控制面）**：草稿字段、renderer、UI、发布 diff。
