import { useState } from 'react';
import { useQuery } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Card, ErrorBox, Loading } from '../../components/common';
import { delta, eps } from '../../lib/format';
import type { Budget, BudgetHistory, Dataset } from '../../lib/types';
import { t } from '../../i18n/en';

export interface Point {
  t: number;
  /** cumulative epsilon in micro-units, as a float only for plotting */
  v: number;
}

const HOUR_MS = 3_600_000;

/**
 * Series from GET /datasets/:id/budget/history, already accumulated by the server.
 * An hourly point has the start of the hour but the total at its end, so we draw it at the end
 * and add a starting point before the first one. Otherwise a single busy hour is just a dot.
 */
export function fromHistory(h: BudgetHistory | undefined): Point[] {
  const raw = h?.points ?? [];
  if (h?.bucket !== 'hour' || raw.length === 0) return raw.map((p) => ({ t: +new Date(p.ts), v: Number(p.epsilonSpentMicro) }));
  const first = raw[0];
  const start = { t: +new Date(first.ts), v: Number(first.epsilonSpentMicro) - Number(first.epsilonMicro) };
  return [start, ...raw.map((p) => ({ t: +new Date(p.ts) + HOUR_MS, v: Number(p.epsilonSpentMicro) }))];
}

export function BudgetChart({ points, total }: { points: Point[]; total: number }) {
  const W = 640, H = 220, P = 40;
  const t0 = points[0]?.t ?? 0;
  const t1 = Math.max(points[points.length - 1]?.t ?? 1, t0 + 1);
  const x = (ts: number) => P + ((ts - t0) / (t1 - t0)) * (W - 2 * P);
  const y = (v: number) => H - P - (Math.min(v, total) / (total || 1)) * (H - 2 * P);
  const path = points.map((p, i) => `${i === 0 ? 'M' : 'L'}${x(p.t).toFixed(1)},${y(p.v).toFixed(1)}`).join(' ');
  return (
    <svg viewBox={`0 0 ${W} ${H}`} className="chart" role="img" aria-label={t.detail.budgetChart}>
      <line x1={P} y1={H - P} x2={W - P} y2={H - P} className="axis" />
      <line x1={P} y1={P} x2={P} y2={H - P} className="axis" />
      <line x1={P} y1={P} x2={W - P} y2={P} className="limit" />
      <text x={P + 4} y={P - 6} className="chart-label">{t.detail.budgetTotal}: {eps(total)}</text>
      <text x={P - 6} y={H - P + 14} className="chart-label" textAnchor="end">0</text>
      {path && <path d={path} className="series" fill="none" />}
      {points.map((p) => (
        <circle key={p.t} cx={x(p.t)} cy={y(p.v)} r={3} className="dot" />
      ))}
      {points.length > 0 && (
        <>
          <text x={P} y={H - 6} className="chart-label">{new Date(t0).toLocaleString()}</text>
          <text x={W - P} y={H - 6} className="chart-label" textAnchor="end">{new Date(t1).toLocaleString()}</text>
        </>
      )}
    </svg>
  );
}

export function BudgetPanel({ dataset }: { dataset: Dataset }) {
  const b = useQuery({ queryKey: ['budget', dataset.id], queryFn: () => api.get<Budget>(`/datasets/${dataset.id}/budget`) });
  const [bucket, setBucket] = useState<'hour' | 'query'>('hour');
  const h = useQuery({ queryKey: ['history', dataset.id, bucket], queryFn: () => api.get<BudgetHistory>(`/datasets/${dataset.id}/budget/history?bucket=${bucket}`) });
  if (b.isLoading || h.isLoading) return <Loading />;
  const pts = fromHistory(h.data);
  return (
    <Card title={t.detail.tabs.budget}>
      <ErrorBox error={b.error ?? h.error} />
      {b.data && (
        <dl className="kv">
          <dt>{t.datasets.epsilon}</dt>
          <dd>{eps(b.data.epsilonTotalMicro)}</dd>
          <dt>{t.detail.budgetSpent}</dt>
          <dd>{eps(b.data.epsilonSpentMicro)}</dd>
          <dt>{t.detail.budgetRemaining}</dt>
          <dd>{eps(b.data.epsilonRemainingMicro)}</dd>
          <dt>{t.detail.deltaSpent}</dt>
          <dd>{delta(b.data.deltaSpentPico)} / {delta(b.data.deltaTotalPico)}</dd>
        </dl>
      )}
      <h3>{t.detail.budgetChart}</h3>
      <div className="row">
        <label className="inline">
          {t.detail.bucket}
          <select value={bucket} onChange={(e) => setBucket(e.target.value as 'hour' | 'query')}>
            <option value="hour">{t.detail.perHour}</option>
            <option value="query">{t.detail.perQuery}</option>
          </select>
        </label>
      </div>
      {pts.length === 0 ? <p className="muted">{t.detail.noQueries}</p> : <BudgetChart points={pts} total={Number(dataset.epsilonTotalMicro)} />}
    </Card>
  );
}
