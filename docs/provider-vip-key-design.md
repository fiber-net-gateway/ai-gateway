# Provider VIP 独享 Key 详细设计

## 1. 文档信息

| 项目     | 内容                                                                                  |
| -------- | ------------------------------------------------------------------------------------- |
| 关联设计 | `docs/model-marketplace-design.md`、`docs/user-module-design.md`                      |
| 涉及模块 | `native/ai-server`、`server/src/modules/model-marketplace`、`web/`                    |
| 文档状态 | 详细设计定稿                                                                          |
| 编写日期 | 2026-12-15                                                                            |
| 配置平面 | rnacos（固定分组 `LLM-SERVER`，既有 Data ID `ploto.ai-llm.provider.<provider-name>`） |
| 数据库   | MySQL 8.0+、InnoDB、`utf8mb4`                                                         |

本文给出 Provider 级别 `vip-key` 功能的完整设计，覆盖 Nacos 配置契约、C++23 `ai-server` 数据面、
Fastify/MySQL 控制面、React 管理台、安全治理与测试验证矩阵。

---

## 2. 设计结论

1. **Nacos 侧互斥拆分（形态 B）**：`ploto.ai-llm.provider.<provider-name>` 中 `data.api-tokens`
   仅承载普通用户共享池；`data.vip-key` 按 `authed-user` 分组直接承载该用户独享的
   `api-tokens: [{ name, token }]`。未配置 VIP Key 时省略 `data.vip-key`，保持存量配置 MD5 不变。
2. **强排他与 1:N 归属**：同一 Provider 内，1 位 `authed-user` 可独享 1..N 把上游 Key（支持多 Key
   负载均衡与同用户 VIP Key 间故障转移）；1 把上游 Key 最多只能归属 1 位 `authed-user`，且绝不出现在
   普通用户共享池中。
3. **Provider 内严格隔离、不降级共享池**：当请求命中当前 Provider 的 `vip-key` 时，仅从该用户的独享
   Key 集合选择；当这些 VIP Key 全部冷却或失败时，**绝不降级**到当前 Provider 的共享池 `api-tokens`。
4. **模型级多 Provider 容灾保持不变**：若逻辑模型绑定多个 Provider（如 `[P1, P2]` 或含
   `fallback-provider`），`P1` 上 VIP Key 全部不可用时，允许按既有 `ExecutionPlan` 策略切往 `P2`
   或备用 Provider；若全部候选均无可用 Token，则透传上游错误或返回 HTTP `503 provider_token_unavailable`。
5. **纯 VIP Provider 防误判**：仅当 `data.api-tokens` 与 `data.vip-key` **同时为空**时，才视为无凭据
   （`NO_CREDENTIALS`）直连；若 `api-tokens` 为空而 `vip-key` 非空，普通用户命中该 Provider 必须判定为
   `token_unavailable`，绝不发送无鉴权头的上游请求。
6. **控制面单一密文存储 + 发布分流**：MySQL 中所有上游 Key 仍统一由 `marketplace_provider_tokens` +
   `managed_secrets` 托管（不重复存密文），通过新增版本化表 `marketplace_provider_vip_keys` 记录归属关系；
   管理员可在共享池与 VIP 用户之间直接划转 Key 而无需重填密钥，发布到 rnacos 时由 `renderer.ts` 自动互斥分流。
7. **VIP 用户来源于控制台用户表**：控制面配置 VIP 绑定时，限定从 `users` 表中点选已有用户（新建绑定要求
   `ACTIVE` 状态），防止手工输入导致用户名拼写错误。
8. **配置三态分离与单表 SQL**：草稿保存、rnacos 发布成功、以及 `ai-server` 实例实际生效三态继续严格分离；
   控制面全部运行时 SQL 严格遵守单表查询规则，不引入 `JOIN` 或 `INSERT ... SELECT`。

---

## 3. 总体架构与数据流

```mermaid
flowchart LR
    ADMIN[管理员 React] --> ROUTES[Fastify marketplace routes]
    ROUTES --> SVC[ModelMarketplaceService]
    SVC --> USERS[UserStore users]
    SVC --> STORE[MarketplaceStore]
    SVC --> SEC[MarketplaceSecretService]
    STORE --> MYSQL[(MySQL versioned tables)]
    SEC --> MYSQL
    SVC --> RENDER[renderer.ts 互斥分流渲染]
    RENDER --> RN[rnacos LLM-SERVER provider Data ID]
    RN --> CODEC[ai-server LlmConfigCodec]
    CODEC --> SNAP[ProviderConfigSnapshot]
    SNAP --> PLAN[ExecutionPlan resolve_token_pool]
    PLAN --> UPSTREAM[Upstream LLM Provider]
```

### 3.1 涉及文件清单

- **数据面（`native/ai-server/`）**：
  - `src/config/LlmConfigSnapshot.h`、`src/config/LlmConfigSnapshot.cpp`
  - `src/config/LlmConfigCodec.cpp`
  - `src/provider/ProviderRuntime.h`、`src/provider/ProviderRuntime.cpp`
  - `src/provider/ExecutionPlan.h`、`src/provider/ExecutionPlan.cpp`
  - `src/server/LlmRequestHandler.cpp`
  - `tests/LlmConfigCodecTest.cpp`、`tests/ExecutionPlanTest.cpp` 及端到端集成测试
- **控制面（`server/`）**：
  - `src/database/migrations/012-provider-vip-keys.ts` 及 `src/database/migrate.ts`
  - `src/modules/model-marketplace/types.ts`
  - `src/modules/model-marketplace/schemas.ts`
  - `src/modules/model-marketplace/validation.ts`
  - `src/modules/model-marketplace/renderer.ts`
  - `src/modules/model-marketplace/memory-store.ts`、`mysql-store.ts`
  - `src/modules/model-marketplace/service.ts`、`routes.ts`
  - `src/modules/model-marketplace/model-marketplace.test.ts`、`src/database/migrations/migrations.test.ts`
- **管理台（`web/`）**：
  - `src/api/model-marketplace.ts`
  - `src/components/model-marketplace/types.ts`、`TokenPoolEditor.tsx`
  - `src/pages/ProvidersPage.tsx`、`ModelDetailPage.tsx`
  - `src/i18n/messages.ts`

---

## 4. Nacos 配置协议契约

复用既有配置组 `LLM-SERVER` 与固定 Data ID `ploto.ai-llm.provider.<provider-name>`，不新增 Data ID。

### 4.1 JSON 结构（形态 B）

```json
{
  "version": 1,
  "data": {
    "provider": "openai-prod-ab12",
    "baseurl": "https://api.openai.com",
    "api-tokens": [
      { "name": "shared-1", "token": "sk-shared-1" },
      { "name": "shared-2", "token": "sk-shared-2" }
    ],
    "vip-key": [
      {
        "authed-user": "alice",
        "api-tokens": [
          { "name": "vip-alice-1", "token": "sk-vip-1" },
          { "name": "vip-alice-2", "token": "sk-vip-2" }
        ]
      },
      {
        "authed-user": "bob",
        "api-tokens": [{ "name": "vip-bob-1", "token": "sk-vip-3" }]
      }
    ],
    "protocol": [
      {
        "type": "openai-chat-completions",
        "path": "/v1/chat/completions",
        "model": "gpt-4o"
      }
    ]
  }
}
```

### 4.2 字段规范与解析约束

| 字段路径                      | 类型 / C++ 别名              | 必填 | 语义与约束                                                                                             |
| ----------------------------- | ---------------------------- | ---- | ------------------------------------------------------------------------------------------------------ |
| `data.api-tokens`             | `Array<Token>` / `apiTokens` | 可选 | 普通用户共享备选池；不含已分配给 VIP 用户的 Key                                                        |
| `data.vip-key`                | `Array<VipEntry>` / `vipKey` | 可选 | 缺省、`null` 或 `[]` 均视为无 VIP 配置；控制面无 VIP 分配时**省略该字段**                              |
| `data.vip-key[i].authed-user` | `string` / `authedUser`      | 必填 | 非空、合法 UTF-8、`1..64` 字节（与 BT1 `username` 约束一致）；同一 Provider 内唯一（`DuplicateValue`） |
| `data.vip-key[i].api-tokens`  | `Array<Token>` / `apiTokens` | 必填 | 必须为**非空数组**；元素为 `{ name, token }`，均非空                                                   |

### 4.3 跨池校验与确定性规则

1. **明文 `token` 不跨池查重**：`ai-server` 不检查 `token` 明文值是否在 `api-tokens` 与 `vip-key` 之间重复
   （控制面分流渲染保证互斥，同时避免数据面错误信息暴露密钥上下文）。
2. **`name` 在同一 Provider 内全局唯一**：跨 `data.api-tokens` 与全部 `data.vip-key[*].api-tokens` 校验
   `name` 唯一（冲突返回 `DuplicateValue`），确保 `ProviderRuntimeState` 按 `token_name` 冷却不串扰，且审计
   与 CAT 中 `token_name` 无歧义。
3. **确定性渲染顺序**：控制面输出时，`data.api-tokens` 按 `name` 升序、`data.vip-key` 按 `authed-user` 升序、
   各条目内部 `api-tokens` 按 `name` 升序，保证 `safeContentDigest` 与 rnacos MD5 稳定可复现。

---

## 5. 数据面详细设计（`native/ai-server`）

遵循性能优先原则：配置加载期完成校验与排序，请求热路径零堆分配、零 `std::string` 构造。

### 5.1 配置快照数据结构（`LlmConfigSnapshot.h/.cpp`）

```cpp
struct ProviderVipKey {
    std::string authed_user;
    std::vector<ProviderApiToken> api_tokens;
};

struct ProviderTokenPoolView {
    std::span<const ProviderApiToken> tokens;
    bool is_vip = false;
};

struct ProviderConfigSnapshot {
    ConfigMetadata metadata;
    std::string name;
    std::string base_url;
    std::vector<ProviderApiToken> api_tokens; // 仅共享池
    std::vector<ProviderVipKey> vip_keys;     // 按 authed_user 升序排列
    std::vector<ProviderProtocol> protocols;

    [[nodiscard]] bool has_any_tokens() const noexcept {
        return !api_tokens.empty() || !vip_keys.empty();
    }

    [[nodiscard]] ProviderTokenPoolView resolve_token_pool(std::string_view username) const noexcept;
    [[nodiscard]] const ProviderProtocol *find_protocol(ProviderProtocolType type) const noexcept;
};
```

`resolve_token_pool(username)` 实现语义：

- 若 `vip_keys.empty()`，O(1) 返回 `{ api_tokens, false }`。
- 否则在有序向量 `vip_keys` 上以 `std::string_view` 执行 `std::lower_bound`（O(log U)，零堆分配）：
  - 命中 `it->authed_user == username`：返回 `{ it->api_tokens, true }`；
  - 未命中：返回 `{ api_tokens, false }`。

### 5.2 配置解析（`LlmConfigCodec.cpp`）

在 `parse_provider_config` 中：

1. 抽出内部辅助函数解析 `{ name, token }` 数组，共享同一个 `std::unordered_set<std::string> seen_token_names`，
   校验 `name` 与 `token` 非空且 `name` 在整个 Provider 内唯一。
2. 解析可选字段 `find_alias(data, {"vip-key", "vipKey"})`：
   - 缺省或 `null` 直接跳过；
   - 否则必须为数组，逐项校验对象、`authed-user`（别名 `authedUser`）与 `api-tokens`（别名 `apiTokens`）；
   - `authed-user` 校验非空、长度 `<= kBt1MaxUsernameBytes`（64）、`json::utf8_validate(...)` 合法、且通过
     `seen_vip_users` 保证同 Provider 内不重复；
   - `api-tokens` 必须非空数组，复用 `{ name, token }` 解析逻辑并写入共享的 `seen_token_names`。
3. 解析结束后对 `snapshot.vip_keys` 按 `authed_user` 升序排序。
4. 任一字段校验失败时，由既有 `LlmConfigManager` 拒绝整份配置并保留旧快照，不影响在线流量。

### 5.3 执行计划与选池逻辑（`ExecutionPlan.h/.cpp` & `LlmRequestHandler.cpp`）

- `resolve_execution_plan` 函数签名新增 `std::string_view username`，由 `LlmRequestHandler` 直接传入
  `authenticated->principal().username()`。
- `ResolvedProviderAttempt` 新增 `bool vip_token = false;`（保持 `std::is_trivially_copyable_v` 断言通过）。
- `attempt_capacity(providers, username)` 针对每个 Provider 按 `has_any_tokens()` 与
  `resolve_token_pool(username).tokens.size()` 精确计算候选上界，避免在 `BufPool` 中过度预分配。
- `build_candidates(...)` 对每个候选 Provider 的选池逻辑：
  1. 若 `!provider.config->has_any_tokens()`：判定为无凭据（`NO_CREDENTIALS`）Provider，发射 1 条
     `api_token = nullptr` 候选。
  2. 否则调用 `auto pool = provider.config->resolve_token_pool(username);`：
     - 若 `pool.tokens.empty()`（例如纯 VIP Provider 遇到普通用户）：置 `group.token_unavailable = true;` 并
       `continue;`（绝不发射无凭据请求）。
     - 遍历 `pool.tokens`，仅收集 `!token.token.empty() && runtime.token_available(token.name, now)` 的候选，
       设置 `attempt.api_token = &token`、`attempt.vip_token = pool.is_vip`，并使用既有
       `token_score(route_key, provider.name, token.name)` 排序。
     - 若 `available_tokens == 0`：置 `group.token_unavailable = true;`（严格不回退共享池）。
- **请求错误语义**：
  - VIP Key 在实时请求中遇到 429 / 401 / 403 且当前 Provider 下无其他可用 VIP Key：
    - 若执行计划中存在其他主 Provider（如 `P2`）或启用的 `fallback-provider`，按既有 `select_provider_retry`
      切往下一个候选 Provider；
    - 若无其他候选，直接向客户端返回上游错误响应，同时将该 VIP Token 标记冷却（429 默认 30s 或 `Retry-After`，
      401/403 默认 5m）。
  - 冷却期内后续请求若所有候选均无可用 Token：`resolve_execution_plan` 返回
    `ExecutionPlanErrorCode::ProviderTokenUnavailable`，映射为 HTTP **503 `provider_token_unavailable`**。

### 5.4 运行时冷却状态维护（`ProviderRuntime.h/.cpp`）

- 扩展 `ProviderRuntimeState::retain_tokens`（可重载或接收 `const ProviderConfigSnapshot &`），同时保留
  `config.api_tokens` 与全部 `config.vip_keys[*].api_tokens` 中存在的 `token_name`。
- `ProviderRuntimeRegistry::reconcile` 传入完整 `ProviderConfigSnapshot`，避免配置热刷新误清 VIP Key 的
  429/401 冷却退避状态。
- 因为同一 Provider 内 `token.name` 全局唯一，`mark_token_unavailable` / `record_success` / `token_available`
  天然实现 VIP Token 与共享 Token、以及不同 VIP 用户之间的冷却隔离。

### 5.5 审计与可观测性

- **审计记录（`LlmRequestHandler.cpp`）**：`ProviderAttemptAudit` 已有 `token_name` 字段（不记录明文），
  新增 `bool vip_token = false;`，在审计 JSON 尝试明细与 CAT Provider Transaction 数据（如 `vip=1` / `vip=0`）
  中记录，便于验证 VIP 流量命中情况与排障。
- **Prometheus 指标**：严禁新增 `username`、`token_name` 等高基数标签；现有 Provider 级指标保持不变。

---

## 6. 控制面与数据库详细设计（`server/`）

### 6.1 数据库迁移（`012-provider-vip-keys.ts`）

遵循版本化草稿/不可变发布模型与单表 SQL 规范，新增表 `marketplace_provider_vip_keys`：

```sql
CREATE TABLE IF NOT EXISTS marketplace_provider_vip_keys (
  version_id  BINARY(16) NOT NULL,
  provider_id BINARY(16) NOT NULL,
  token_id    BINARY(16) NOT NULL,
  user_id     BINARY(16) NOT NULL,
  username    VARCHAR(64) CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_bin NOT NULL,
  updated_by  BINARY(16) NOT NULL,
  updated_at  DATETIME(6) NOT NULL,
  PRIMARY KEY (version_id, token_id),
  KEY idx_provider_vip_keys_provider (version_id, provider_id, user_id),
  KEY idx_provider_vip_keys_user (version_id, user_id, provider_id),
  CONSTRAINT chk_provider_vip_key_username_bytes CHECK (OCTET_LENGTH(username) BETWEEN 1 AND 64),
  CONSTRAINT fk_provider_vip_key_version  FOREIGN KEY (version_id)  REFERENCES configuration_versions (id),
  CONSTRAINT fk_provider_vip_key_provider FOREIGN KEY (provider_id) REFERENCES marketplace_providers (id),
  CONSTRAINT fk_provider_vip_key_token    FOREIGN KEY (token_id)    REFERENCES marketplace_provider_tokens (id),
  CONSTRAINT fk_provider_vip_key_user     FOREIGN KEY (user_id)     REFERENCES users (id),
  CONSTRAINT fk_provider_vip_key_updater  FOREIGN KEY (updated_by)  REFERENCES users (id)
) ENGINE = InnoDB DEFAULT CHARSET = utf8mb4
```

关键设计点：

- **`PRIMARY KEY (version_id, token_id)`**：数据库层强约束同一配置版本下 1 把 Token 最多归属 1 位 VIP 用户。
- **冗余 `username`**：满足严格单表 SQL 规范——`loadVersion` 仅增加一条单表查询
  `SELECT ... FROM marketplace_provider_vip_keys WHERE version_id = UUID_TO_BIN(?)`，无需 `JOIN users`
  即可在 TypeScript `assembleVersion` 中组装，同时保证冻结 Release 历史快照不可变。
- **版本冻结与回滚**：`saveDraft` 与 `createRelease` 在事务内以参数化批量 `INSERT` 写入新版本，严禁使用
  `INSERT ... SELECT`；回滚或查看历史 Release 天然还原历史 VIP Key 分配。

### 6.2 领域模型与 API 契约（`types.ts`、`schemas.ts`、`routes.ts`）

#### 领域记录

```ts
export interface MarketplaceProviderVipKeyRecord {
  userId: string
  username: string
  tokenIds: string[]
}

// MarketplaceProviderRecord 新增字段：
vipKeys: MarketplaceProviderVipKeyRecord[]
```

#### 写接口入参（`ProviderMutationInput`）

```ts
export interface ProviderVipKeyMutationInput {
  userId: string
  tokenNames: string[]
}

// ProviderMutationInput 新增可选字段：
vipKeys?: ProviderVipKeyMutationInput[]
```

- **为何入参用 `tokenNames` 而非 `tokenIds`**：支持管理员在一次保存中“新增上游 Token + 立即分配给 VIP 用户”
  （新建 Token 在保存前尚无服务端生成的 `tokenId`）。服务端先完成 `authentication.tokens` 变更得到最终
  `tokenName -> tokenId` 映射，再解析生成 `vipKeys` 落库。
- `schemas.ts` 同步校验 `vipKeys`：`maxItems: 100`，`userId` 为 UUID，`tokenNames` 为非空字符串数组
  （`minItems: 1, maxItems: 100`）。

#### 读接口视图（Safe View，不含明文）

```ts
export interface ProviderTokenSafeView {
  id: string
  name: string
  configured: true
  fingerprintSuffix: string
  updatedAt: string
  vipOwner: { userId: string; username: string } | null
}

export interface ProviderVipKeySafeView {
  userId: string
  username: string
  tokenIds: string[]
  tokenNames: string[]
}

// ProviderAdminView 新增字段：
vipKeys: ProviderVipKeySafeView[]
sharedTokenCount: number
vipTokenCount: number
```

#### 单 Token 独立操作接口联动（`PATCH .../providers/:providerId/tokens/:tokenId`）

- `secretAction: 'replace'`（密钥轮换）：`tokenId` 不变，自动保留既有 VIP 归属关系，VIP 用户无感切换新密钥。
- `secretAction: 'delete'`：若该 `tokenId` 当前存在于 `provider.vipKeys` 中，返回 HTTP **`409`
  `PROVIDER_TOKEN_BOUND_TO_VIP_USER`** 拒绝直接删除，提示管理员先解除 VIP 绑定，避免误删导致 VIP 独享通道中断。

### 6.3 三阶段校验规则（`validation.ts` & `service.ts`）

1. **字段级校验（保存草稿前）**：
   - `authentication.mode === 'NO_CREDENTIALS'` 时不允许配置非空 `vipKeys`（`422 PROVIDER_VIP_KEY_REQUIRES_TOKEN_POOL`）；
   - `vipKeys` 中 `userId` 不可重复（`422 PROVIDER_VIP_USER_DUPLICATE`）；
   - 每个条目的 `tokenNames` 不可为空且内部不可重复（`422 PROVIDER_VIP_TOKEN_REQUIRED` / `PROVIDER_VIP_TOKEN_DUPLICATE`）；
   - 每个 `tokenName` 必须存在于本次保存后有效（非 `delete`）的 `authentication.tokens` 中
     （`422 PROVIDER_VIP_TOKEN_NOT_FOUND`）；
   - 同一 `tokenName` 不可同时分配给多位 VIP 用户（`422 PROVIDER_VIP_TOKEN_CONFLICT`），错误详情包含精确字段路径。
2. **关系级校验（保存草稿 & 环境校验）**：
   - 通过单表查询 `userStore.getUserById` 验证 `userId` 存在：
     - 新增或修改绑定指向不存在用户时返回 `422 PROVIDER_VIP_USER_NOT_FOUND`；
     - 新增绑定指向非 `ACTIVE` 用户（`PENDING`/`SUSPENDED`/`DELETED`）时返回 `422 PROVIDER_VIP_USER_INACTIVE`；
     - 草稿中历史已存在的 VIP 用户后续被停用或删除时，在 `validateEnvironment` 中输出 **`WARNING`
       （`PROVIDER_VIP_USER_INACTIVE`）**，不破坏已保存草稿与历史 Release。
3. **环境依赖图级校验（`validateEnvironment`）**：
   - 当某 Provider 配置了 `vipKeys` 且剩余共享池 Token 数为 `0` 时，输出 **`WARNING`
     （`PROVIDER_SHARED_POOL_EMPTY`）**，明确提醒普通用户将无法路由到该 Provider（允许通过以支持纯 VIP Provider）。

### 6.4 渲染分流与明文安全（`renderer.ts`）

在 `renderProvider` 中：

1. 根据 `provider.vipKeys` 构建 `tokenId -> username` 映射，将 `provider.tokens` 划分为：
   - `sharedTokens`：未绑定 VIP 的 Token（按 `name` 升序）；
   - `vipGroups`：按 `username` 升序聚合的 VIP Token 列表（组内按 `name` 升序）。
2. 分别通过 `secrets.decryptForPublication(...)` 解密后在 `finally` 中逐个 `secret.dispose()`；构造完 JSON 字符串
   后立即清空临时数组中的所有明文 `token = ''`。
3. 仅当 `vipGroups.length > 0` 时写入 `data['vip-key']`，否则省略该键。
4. `containsSecret` 设为 `sharedTokens.length > 0 || vipGroups.length > 0`。

### 6.5 MFA 与审计安全（`routes.ts` & `service.ts`）

- **生产环境二次认证**：`mutationNeedsFreshMfa` 新增判断——在 `production` 环境下，只要 `vipKeys` 发生新增、修改
  或删除（含创建 Provider 时携带非空 `vipKeys`），均要求 5 分钟内完成 MFA（`needsFreshMfa`）。
- **安全审计**：`audit_events` 仅记录 `providerId`、`vipKeys` 变更摘要（`userId`、`username`、`tokenNames`），
  绝不记录 Token 明文或密文。

---

## 7. 管理台前端设计（`web/`）

### 7.1 Provider 编辑页（`ProvidersPage.tsx` & `TokenPoolEditor.tsx`）

1. **Token 池分区增强（`TokenPoolEditor`）**：
   - 每行 Token 旁展示清晰的文字归属徽标（不以颜色作为唯一指示）：`共享池` 或 `VIP 独享 · @alice`。
   - 对已分配给 VIP 的 Token 点击删除时，提示需先在下方「VIP 独享 Key」分区解除归属（或在二次确认弹窗中
     明确告知将同时移除 `@alice` 的该条 VIP 绑定）。
   - 支持直接对已保存 Token 划入/移出 VIP 分配，**无需重新输入密钥明文**。
2. **新增「VIP 独享 Key」分区**（仅 `BEARER_TOKEN_POOL` 模式展示）：
   - **容量状态条**：以文字与数字同时展示 `总 Token: N ｜ 共享池: M ｜ VIP 独享: K（覆盖 U 位用户）`。
   - **空共享池提示横幅**：当 `M === 0 && K > 0` 时显示醒目提示：“当前所有上游 Token 均已分配给 VIP 用户，
     普通用户请求将不会使用此 Provider（共享池为 0）。”
   - **用户分配行**：
     - 用户选择器复用 `/api/admin/users` 搜索接口（过滤 `status=ACTIVE`），展示 `username` 与 `displayName`，
       已选用户不可重复添加；
     - Token 多选区列出当前 Provider 全部有效（非删除）Token，已被其他 VIP 用户占用的 Token 置灰禁用并标注
       “已分配给 `@other`”，防误操作。
3. **三态提示保持**：保存后继续提示“Provider 草稿已保存；尚未发布到 rnacos，也未证明 `ai-server` 实例生效。”

### 7.2 Provider 列表页与模型详情页（`ProvidersPage.tsx` & `ModelDetailPage.tsx`）

- Provider 列表卡片 Token 统计改为展示：`共 N 个（共享 M / VIP K）`。
- `ModelDetailPage` 展示绑定 Provider 的 Token 列表时，每项展示 `tokenName`、指纹后 6 位及归属标签
  （`共享池` / `VIP · @username`），绝不展示明文。

---

## 8. 灰度上线顺序与兼容边界

1. **推荐发布顺序**：
   1. 先全量升级 `native/ai-server` 数据面实例（支持解析 `vip-key` 与纯 VIP Provider 的 `has_any_tokens()` 判定）；
   2. 再升级控制面 `server/` + `web/` 并执行 MySQL 迁移 `012-provider-vip-keys.ts`；
   3. 最后在控制台配置 Provider 的 VIP 独享 Key 并执行 Release 发布到 rnacos。
2. **兼容性保证**：
   - 因为 `vip-key` 与 `api-tokens` 互斥拆分，即使旧版 `ai-server` 收到带 `vip-key` 的配置，也**绝不会**把 VIP
     Key 错分给普通用户；
   - 唯一需要注意的旧版边界是“纯 VIP Provider（`api-tokens: []` 且 `vip-key` 非空）”：旧版 `ai-server` 会将
     `api-tokens` 为空误判为 `NO_CREDENTIALS`，因此配置纯 VIP Provider 前必须确保数据面已升级完成。

---

## 9. 测试与验证矩阵

### 9.1 Native 数据面（`HTTP` 与 `FILE` 两种编译变体均需通过）

- **`LlmConfigCodecTest`**：
  - 合法形态 B 解析、`vipKey`/`authedUser`/`apiTokens` 别名兼容、`vip-key` 缺省/`null`/空数组；
  - 异常拒绝：重复 `authed-user`、非法/超长/非 UTF-8 `authed-user`、`vip-key[i].api-tokens` 为空数组、
    Token `name` 或 `token` 为空、同一 Provider 跨 `api-tokens` 与 `vip-key` 或跨多个 VIP 用户的 `name` 重复；
  - 确认同一明文 `token` 不触发数据面重复校验（按契约放行）。
- **`ExecutionPlanTest`**：
  - VIP 用户仅命中自身独享 Key，多把 VIP Key 按 `token_score` 排序；
  - 普通用户仅命中共享池 `api-tokens`，绝不选中任何 VIP Key；
  - VIP 用户独享 Key 全部冷却后，**绝不降级**到当前 Provider 共享池：单 Provider 返回 `ProviderTokenUnavailable`，
    多 Provider 模型允许切到 `P2` / `fallback-provider`；
  - 纯 VIP Provider（`api-tokens` 为空、`vip-key` 非空）下，VIP 用户正常命中独享 Key，普通用户返回
    `ProviderTokenUnavailable`（绝不生成 `api_token == nullptr` 的无凭据 attempt）；
  - `ProviderRuntimeRegistry::reconcile` 在配置刷新后同时保留共享 Token 与 VIP Token 的冷却状态，且 VIP 429
    冷却不影响共享池或其他 VIP 用户。
- **Loopback 端到端集成测试**：
  - 真实 HTTP 请求按 BT1 `authed_user` 携带对应上游 `Authorization: Bearer <token>`；
  - 验证审计记录包含 `token_name` 与 `vip_token` 标记，且无任何 Token 明文泄露。

### 9.2 Control Plane（`server/`）

- `migrations.test.ts`：验证 `012-provider-vip-keys.ts` 建表、约束与单表 SQL 规则。
- `model-marketplace.test.ts`：
  - 创建/更新 Provider 草稿保存 `vipKeys`（含“新建 Token 并立即分配 VIP”与“共享 Token 划转 VIP / 退回共享”）；
  - 冻结 Release 不可变快照与历史版本回滚；
  - `renderer.ts` 互斥分流渲染、确定性排序、无 VIP 时省略 `vip-key`、纯 VIP Provider `containsSecret === true`、
    以及渲染后明文清理；
  - 单 Token `replace` 保留 VIP 绑定、单 Token `delete` 对 VIP 绑定 Token 返回 `409`；
  - 三阶段校验（重复用户/重复 Token/指向不存在或删除中 Token/`NO_CREDENTIALS` 禁用/非 `ACTIVE` 用户/空共享池
    `WARNING`）；
  - 生产环境修改 `vipKeys` 触发 `REAUTHENTICATION_REQUIRED`（MFA 校验），审计事件不含明文。
