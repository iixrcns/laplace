import { useState } from 'react';
import { useMutation, useQuery } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Badge, Card, ErrorBox, Loading, useOrgDatasets } from '../../components/common';
import { dt } from '../../lib/format';
import type { AuditRow } from '../../lib/types';
import { t } from '../../i18n/en';

interface Filters {
  from: string;
  to: string;
  actor: string;
  action: string;
  dataset: string;
}
const EMPTY: Filters = { from: '', to: '', actor: '', action: '', dataset: '' };

export function auditQuery(f: Filters, extra: Record<string, string> = {}): string {
  const p = new URLSearchParams();
  if (f.from) p.set('from', new Date(f.from).toISOString());
  if (f.to) p.set('to', new Date(f.to).toISOString());
  if (f.actor.trim()) p.set('actor', f.actor.trim());
  if (f.action.trim()) p.set('action', f.action.trim());
  if (f.dataset) p.set('dataset', f.dataset);
  for (const [k, v] of Object.entries(extra)) p.set(k, v);
  const s = p.toString();
  return s ? `?${s}` : '';
}

interface Verify {
  ok: boolean;
  checked: number;
  firstBrokenId: string | null;
  reason?: string;
}

export function AuditPage() {
  const [draft, setDraft] = useState<Filters>(EMPTY);
  const [applied, setApplied] = useState<Filters>(EMPTY);
  const [extra, setExtra] = useState<AuditRow[]>([]);
  const ds = useOrgDatasets();
  const q = useQuery({ queryKey: ['audit', applied], queryFn: () => api.get<AuditRow[]>(`/audit${auditQuery(applied, { limit: '100' })}`) });
  const more = useMutation({
    mutationFn: (before: string) => api.get<AuditRow[]>(`/audit${auditQuery(applied, { limit: '100', before })}`),
    onSuccess: (rows) => setExtra((l) => [...l, ...rows]),
  });
  const verify = useMutation({ mutationFn: () => api.get<Verify>('/audit/verify') });
  const exp = useMutation({
    mutationFn: async () => {
      const csv = await api.text(`/audit/export.csv${auditQuery(applied)}`);
      const url = URL.createObjectURL(new Blob([csv], { type: 'text/csv' }));
      const a = document.createElement('a');
      a.href = url;
      a.download = 'audit.csv';
      a.click();
      URL.revokeObjectURL(url);
    },
  });
  const rows = [...(q.data ?? []), ...extra];
  const last = rows[rows.length - 1];
  const set = (k: keyof Filters) => (e: { target: { value: string } }) => setDraft({ ...draft, [k]: e.target.value });
  return (
    <Card
      title={t.audit.title}
      actions={
        <>
          <button onClick={() => verify.mutate()} disabled={verify.isPending}>{t.audit.verify}</button>
          <button onClick={() => exp.mutate()} disabled={exp.isPending}>{t.audit.exportCsv}</button>
        </>
      }
    >
      {verify.data && (
        <div className={`alert ${verify.data.ok ? 'alert-ok' : 'alert-error'}`} role="status">
          {verify.data.ok ? (
            <>
              <strong>OK</strong> · {t.audit.verifyOk} ({verify.data.checked} {t.audit.verifyChecked})
            </>
          ) : (
            <>
              <strong>{t.audit.verifyBroken} {verify.data.firstBrokenId}</strong>
              {verify.data.reason && <> · {verify.data.reason}</>}
            </>
          )}
        </div>
      )}
      <form
        className="row wrap"
        onSubmit={(e) => {
          e.preventDefault();
          setExtra([]);
          setApplied(draft);
        }}
      >
        <label>
          {t.audit.from}
          <input type="datetime-local" value={draft.from} onChange={set('from')} />
        </label>
        <label>
          {t.audit.to}
          <input type="datetime-local" value={draft.to} onChange={set('to')} />
        </label>
        <label>
          {t.audit.actor}
          <input value={draft.actor} onChange={set('actor')} />
        </label>
        <label>
          {t.audit.action}
          <input value={draft.action} onChange={set('action')} placeholder="QUERY_EXECUTED" />
        </label>
        <label>
          {t.audit.dataset}
          <select value={draft.dataset} onChange={set('dataset')}>
            <option value="">{t.audit.allDatasets}</option>
            {ds.data?.map((d) => (
              <option key={d.id} value={d.id}>
                {d.name}
              </option>
            ))}
          </select>
        </label>
        <button className="primary">{t.audit.apply}</button>
      </form>
      <ErrorBox error={q.error ?? verify.error ?? exp.error ?? more.error} />
      {q.isLoading && <Loading />}
      {!!rows.length && (
        <table>
          <thead>
            <tr>
              <th>{t.audit.id}</th>
              <th>{t.audit.time}</th>
              <th>{t.audit.action}</th>
              <th>{t.audit.actorColumn}</th>
              <th>{t.audit.payload}</th>
            </tr>
          </thead>
          <tbody>
            {rows.map((r) => (
              <tr key={r.id}>
                <td>{r.id}</td>
                <td>{dt(r.ts)}</td>
                <td>
                  <Badge>{r.action}</Badge>
                </td>
                <td className="small" title={r.actorId ?? undefined}>
                  {r.actorEmail ?? r.actorId ?? '-'}
                </td>
                <td>
                  <code className="sql-cell">{JSON.stringify(r.payload)}</code>
                </td>
              </tr>
            ))}
          </tbody>
        </table>
      )}
      {q.data && q.data.length === 0 && <p className="muted">{t.app.none}</p>}
      {last && rows.length >= 100 && (
        <button onClick={() => more.mutate(String(last.id))} disabled={more.isPending}>
          {t.audit.loadMore}
        </button>
      )}
    </Card>
  );
}
