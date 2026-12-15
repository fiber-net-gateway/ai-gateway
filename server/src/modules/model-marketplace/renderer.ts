import type {
  MarketplaceModelRecord,
  MarketplaceSecretService,
  MarketplaceVersionRecord,
  RenderedResource,
} from './types.js'
import { int64JsonLiteral } from './config-contract.js'

const protocolOrder = {
  OPENAI_CHAT_COMPLETIONS: 0,
  ANTHROPIC_MESSAGES: 1,
  OPENAI_RESPONSES: 2,
  OPENAI_EMBEDDING: 3,
} as const

const protocolType = {
  OPENAI_CHAT_COMPLETIONS: 'openai-chat-completions',
  ANTHROPIC_MESSAGES: 'anthropic-messages',
  OPENAI_RESPONSES: 'openai-responses',
  OPENAI_EMBEDDING: 'openai-embedding',
} as const

function stringifyConfig(value: unknown): string {
  return JSON.stringify(value).replace(/"__marketplace_int64_([0-9]+)"/gu, '$1')
}

export async function renderProviderResources(
  version: MarketplaceVersionRecord,
  secrets: MarketplaceSecretService,
  configVersion = version.schemaVersion,
): Promise<RenderedResource[]> {
  const referencedProviderIds = new Set(
    version.models.flatMap((model) => model.providerBindings.map((binding) => binding.providerId)),
  )
  const providers = version.providers.filter(
    (provider) => referencedProviderIds.has(provider.id) && !provider.archivedAt,
  )
  const resources: RenderedResource[] = []
  for (const provider of providers.sort((left, right) =>
    left.providerName.localeCompare(right.providerName, 'en'),
  )) {
    resources.push(await renderProvider(version, provider, secrets, configVersion))
  }
  return resources
}

export async function renderProviderResource(
  version: MarketplaceVersionRecord,
  providerName: string,
  secrets: MarketplaceSecretService,
  configVersion = version.schemaVersion,
): Promise<RenderedResource> {
  const provider = version.providers.find(
    (candidate) => candidate.providerName === providerName && !candidate.archivedAt,
  )
  if (!provider) throw new Error(`frozen Provider is missing: ${providerName}`)
  return renderProvider(version, provider, secrets, configVersion)
}

async function renderProvider(
  version: MarketplaceVersionRecord,
  provider: MarketplaceVersionRecord['providers'][number],
  secrets: MarketplaceSecretService,
  configVersion: number,
): Promise<RenderedResource> {
  const sharedTokens: Array<{ name: string; token: string }> = []
  const vipEntries: Array<{
    'authed-user': string
    'api-tokens': Array<{ name: string; token: string }>
  }> = []
  const tokenById = new Map(provider.tokens.map((token) => [token.id, token]))
  const vipTokenIds = new Set<string>()
  const sortedVipKeys = [...(provider.vipKeys ?? [])].sort((left, right) =>
    left.username.localeCompare(right.username, 'en'),
  )
  for (const entry of sortedVipKeys) {
    for (const tokenId of entry.tokenIds) vipTokenIds.add(tokenId)
  }

  try {
    const sharedRecords = provider.tokens
      .filter((token) => !vipTokenIds.has(token.id))
      .sort((left, right) => left.name.localeCompare(right.name, 'en'))
    for (const token of sharedRecords) {
      const secret = await secrets.decryptForPublication({
        environmentId: version.environmentId,
        providerId: provider.id,
        tokenId: token.id,
        secretId: token.secretId,
      })
      try {
        sharedTokens.push({ name: token.name, token: Buffer.from(secret.bytes).toString('utf8') })
      } finally {
        secret.dispose()
      }
    }

    for (const entry of sortedVipKeys) {
      const entryRecords = entry.tokenIds
        .map((tokenId) => tokenById.get(tokenId))
        .filter((token): token is NonNullable<typeof token> => Boolean(token))
        .sort((left, right) => left.name.localeCompare(right.name, 'en'))
      if (entryRecords.length === 0) continue
      const decrypted: Array<{ name: string; token: string }> = []
      vipEntries.push({ 'authed-user': entry.username, 'api-tokens': decrypted })
      for (const token of entryRecords) {
        const secret = await secrets.decryptForPublication({
          environmentId: version.environmentId,
          providerId: provider.id,
          tokenId: token.id,
          secretId: token.secretId,
        })
        try {
          decrypted.push({ name: token.name, token: Buffer.from(secret.bytes).toString('utf8') })
        } finally {
          secret.dispose()
        }
      }
    }

    const data: Record<string, unknown> = {
      provider: provider.providerName,
      baseurl: provider.baseUrl.replace(/\/+$/u, ''),
      'api-tokens': sharedTokens,
      protocol: [...provider.protocols]
        .sort((left, right) => protocolOrder[left.type] - protocolOrder[right.type])
        .map((protocol) => ({
          type: protocolType[protocol.type],
          path: protocol.path,
          model: protocol.upstreamModelName,
        })),
    }
    if (vipEntries.length > 0) {
      data['vip-key'] = vipEntries
    }

    const content = stringifyConfig({
      version: configVersion,
      data,
    })
    return {
      group: 'LLM-SERVER',
      dataId: `ploto.ai-llm.provider.${provider.providerName}`,
      content,
      containsSecret: sharedTokens.length > 0 || vipEntries.length > 0,
    }
  } finally {
    for (const token of sharedTokens) token.token = ''
    sharedTokens.length = 0
    for (const entry of vipEntries) {
      for (const token of entry['api-tokens']) token.token = ''
      entry['api-tokens'].length = 0
    }
    vipEntries.length = 0
  }
}

function renderModel(
  model: MarketplaceModelRecord,
  providerById: Map<string, MarketplaceVersionRecord['providers'][number]>,
) {
  const primaryProviders = model.providerBindings
    .filter((binding) => binding.routeRole === 'PRIMARY')
    .sort(
      (left, right) =>
        left.sortOrder - right.sortOrder || left.providerId.localeCompare(right.providerId, 'en'),
    )
    .map((binding) => providerById.get(binding.providerId)?.providerName)
    .filter((name): name is string => Boolean(name))
  const fallback = model.providerBindings.find((binding) => binding.routeRole === 'FALLBACK')
  const result: Record<string, unknown> = {
    'model-name': model.logicalModelName,
    providers: primaryProviders,
    'fallback-provider': fallback
      ? (providerById.get(fallback.providerId)?.providerName ?? '')
      : '',
    'allow-user-groups': model.allowUserGroups
      .map((group) => group.name)
      .sort((left, right) => left.localeCompare(right, 'en')),
    'load-balance': {
      policy: 'rendezvous-hash',
      'hash-source': 'prompt-prefix',
      'prefix-max-bytes': model.prefixMaxBytes,
      'max-primary-attempts': model.maxPrimaryAttempts,
      'fallback-enabled': model.fallbackEnabled,
      'retryable-status': [...new Set(model.retryableStatuses)].sort((left, right) => left - right),
    },
  }
  if (model.rateLimit) {
    result['rate-limit'] = {
      'window-duration-millis': int64JsonLiteral(model.rateLimit.windowDurationMillis, true),
      'max-tokens-per-window': int64JsonLiteral(model.rateLimit.maxTokensPerWindow, false),
    }
  }
  if (model.concurrencyLimit) {
    result['concurrency-limit'] = {
      'max-concurrency-per-user': int64JsonLiteral(
        model.concurrencyLimit.maxConcurrencyPerUser,
        true,
      ),
    }
  }
  return result
}

export function renderModelsResource(
  version: MarketplaceVersionRecord,
  configVersion = version.schemaVersion,
): RenderedResource {
  const providerById = new Map(version.providers.map((provider) => [provider.id, provider]))
  return {
    group: 'LLM-SERVER',
    dataId: 'ploto.ai-llm.models',
    content: stringifyConfig({
      version: configVersion,
      data: [...version.models]
        .filter((model) => !model.archivedAt)
        .sort((left, right) => left.logicalModelName.localeCompare(right.logicalModelName, 'en'))
        .map((model) => renderModel(model, providerById)),
    }),
    containsSecret: false,
  }
}
