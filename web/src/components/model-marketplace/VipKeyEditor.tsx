import { AlertTriangle, Crown, Plus, Trash2 } from 'lucide-react'

import type { User } from '../../api/client'
import type { TokenDraftRow, VipKeyDraftRow } from './types'

let nextVipKey = 1

export function newVipKeyRow(): VipKeyDraftRow {
  return { key: nextVipKey++, userId: '', tokenNames: [] }
}

export function existingVipKeyRow(
  userId: string,
  username: string,
  tokenNames: string[],
): VipKeyDraftRow {
  return { key: nextVipKey++, userId, username, tokenNames: [...tokenNames] }
}

export function VipKeyEditor({
  rows,
  tokens,
  users,
  onChange,
}: {
  rows: VipKeyDraftRow[]
  tokens: TokenDraftRow[]
  users: User[]
  onChange: (rows: VipKeyDraftRow[]) => void
}) {
  const availableTokenNames = [
    ...new Set(
      tokens
        .filter((token) => token.action !== 'delete' && token.name.trim().length > 0)
        .map((token) => token.name),
    ),
  ]
  const userById = new Map(users.map((user) => [user.id, user]))
  const assignedTokenOwner = new Map<string, { rowKey: number; label: string }>()
  for (const row of rows) {
    const user = userById.get(row.userId)
    const label = user?.username ?? row.username ?? '其他 VIP'
    for (const tokenName of row.tokenNames) {
      assignedTokenOwner.set(tokenName, { rowKey: row.key, label })
    }
  }
  const selectedUserIds = new Set(rows.map((row) => row.userId).filter(Boolean))
  const totalTokenCount = availableTokenNames.length
  const vipTokenCount = availableTokenNames.filter((name) => assignedTokenOwner.has(name)).length
  const sharedTokenCount = Math.max(totalTokenCount - vipTokenCount, 0)
  const vipUserCount = rows.filter((row) => row.userId && row.tokenNames.length > 0).length

  const updateRow = (key: number, updater: (row: VipKeyDraftRow) => VipKeyDraftRow) =>
    onChange(rows.map((row) => (row.key === key ? updater(row) : row)))

  const toggleToken = (rowKey: number, tokenName: string) => {
    updateRow(rowKey, (current) => {
      const exists = current.tokenNames.includes(tokenName)
      return {
        ...current,
        tokenNames: exists
          ? current.tokenNames.filter((name) => name !== tokenName)
          : [...current.tokenNames, tokenName],
      }
    })
  }

  return (
    <section className="vip-key-editor">
      <header>
        <div>
          <Crown size={17} />
          <span>
            <b>VIP 独享 Key 分配</b>
            <small>
              已分配给 VIP 用户的 Token 将从普通用户共享池移除；VIP 独享 Key
              不可用时不会降级到共享池。
            </small>
          </span>
        </div>
        <button
          className="secondary-button"
          type="button"
          disabled={availableTokenNames.length === 0}
          onClick={() => onChange([...rows, newVipKeyRow()])}
        >
          <Plus size={14} /> 新增 VIP 用户
        </button>
      </header>

      <div className="vip-capacity-strip" aria-live="polite">
        <span>总 Token：{totalTokenCount}</span>
        <span>共享池：{sharedTokenCount}</span>
        <span>
          VIP 独享：{vipTokenCount}（覆盖 {vipUserCount} 位用户）
        </span>
      </div>

      {totalTokenCount > 0 && sharedTokenCount === 0 && vipTokenCount > 0 && (
        <div className="vip-warning-banner" role="status">
          <AlertTriangle size={15} />
          <span>
            当前所有上游 Token 均已分配给 VIP 用户，普通用户请求不会路由到此 Provider（共享池为
            0）。
          </span>
        </div>
      )}

      {rows.length === 0 && (
        <p className="editor-empty">
          尚未配置 VIP 独享 Key；当前所有有效 Token 均供普通用户共享使用。
        </p>
      )}

      {rows.map((row) => {
        const currentUser = userById.get(row.userId)
        const selectableUsers = users.filter(
          (user) =>
            (user.status === 'ACTIVE' || user.id === row.userId) &&
            (!selectedUserIds.has(user.id) || user.id === row.userId),
        )
        return (
          <div className="vip-draft-row" key={row.key}>
            <div className="vip-draft-row-head">
              <label>
                <span>VIP 用户（authed-user）</span>
                <select
                  value={row.userId}
                  onChange={(event) => {
                    const nextUserId = event.target.value
                    const nextUser = userById.get(nextUserId)
                    updateRow(row.key, (current) => ({
                      ...current,
                      userId: nextUserId,
                      username: nextUser?.username,
                    }))
                  }}
                >
                  <option value="">请选择控制台用户…</option>
                  {row.userId && !currentUser && (
                    <option value={row.userId}>
                      {row.username ? `${row.username}（已移除）` : row.userId}
                    </option>
                  )}
                  {selectableUsers.map((user) => (
                    <option key={user.id} value={user.id}>
                      {user.username}
                      {user.displayName && user.displayName !== user.username
                        ? ` · ${user.displayName}`
                        : ''}
                      {user.status !== 'ACTIVE' ? `（${user.status}）` : ''}
                    </option>
                  ))}
                </select>
              </label>
              <button
                className="remove-token-button"
                type="button"
                onClick={() => onChange(rows.filter((candidate) => candidate.key !== row.key))}
              >
                <Trash2 size={14} /> 移除
              </button>
            </div>

            <fieldset className="vip-token-fieldset">
              <legend>分配独享上游 Token</legend>
              {availableTokenNames.length === 0 ? (
                <p className="editor-empty">请先在上方 Bearer Token 池添加并命名上游 Token。</p>
              ) : (
                <div className="vip-token-grid">
                  {availableTokenNames.map((tokenName) => {
                    const checked = row.tokenNames.includes(tokenName)
                    const owner = assignedTokenOwner.get(tokenName)
                    const ownedByOther = Boolean(owner && owner.rowKey !== row.key)
                    return (
                      <label
                        key={tokenName}
                        className={`vip-token-option${checked ? ' is-selected' : ''}${ownedByOther ? ' is-disabled' : ''}`}
                      >
                        <input
                          type="checkbox"
                          checked={checked}
                          disabled={ownedByOther}
                          onChange={() => toggleToken(row.key, tokenName)}
                        />
                        <span>{tokenName}</span>
                        {ownedByOther && owner && <small>已分配给 @{owner.label}</small>}
                      </label>
                    )
                  })}
                </div>
              )}
            </fieldset>
          </div>
        )
      })}
    </section>
  )
}
