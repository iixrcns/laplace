import { useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Badge, Card, ErrorBox, Loading } from '../../components/common';
import { useToast } from '../../lib/toasts';
import { delta, dt, eps } from '../../lib/format';
import type { Approval, ApprovalStatus, Budget } from '../../lib/types';
import { t } from '../../i18n/en';

/** Approving this one won't help: it costs more than the dataset has left. */
export function exceedsBudget(a: Pick<Approval, 'epsilonCostMicro' | 'deltaCostPico'>, b: Budget): boolean {
  return BigInt(a.epsilonCostMicro) > BigInt(b.epsilonRemainingMicro) || BigInt(a.deltaCostPico) > BigInt(b.deltaRemainingPico);
}

function Remaining({ a }: { a: Approval }) {
  const q = useQuery({ queryKey: ['budget', a.datasetId], queryFn: () => api.get<Budget>(`/datasets/${a.datasetId}/budget`) });
  if (!q.data) return <>…</>;
  return (
    <>
      ε {eps(q.data.epsilonRemainingMicro)} / δ {delta(q.data.deltaRemainingPico)}
      {a.status === 'PENDING' && exceedsBudget(a, q.data) && (
        <div className="badge badge-warn small" role="note">
          {t.approvals.overBudget}
        </div>
      )}
    </>
  );
}

function Row({ a, canDecide }: { a: Approval; canDecide: boolean }) {
  const qc = useQueryClient();
  const toast = useToast();
  const [comment, setComment] = useState('');
  const [err, setErr] = useState<string | null>(null);
  const decide = useMutation({
    mutationFn: (d: 'approve' | 'reject') => api.post(`/approvals/${a.id}/${d}`, comment.trim() ? { comment } : {}),
    onSuccess: () => {
      toast.push('success', t.approvals.decided);
      void qc.invalidateQueries({ queryKey: ['approvals'] });
    },
  });
  return (
    <tr>
      <td>
        {a.dataset?.name ?? a.datasetId}
        <div className="muted small">{a.analyst?.email}</div>
        <div className="muted small">{dt(a.createdAt)}</div>
      </td>
      <td>
        <code className="sql-cell">{a.sqlText}</code>
      </td>
      <td>
        ε {eps(a.epsilonCostMicro)}
        <br />δ {delta(a.deltaCostPico)}
      </td>
      <td>
        <Remaining a={a} />
      </td>
      <td>
        {a.status === 'PENDING' && canDecide ? (
          <div className="stack">
            <input aria-label={t.approvals.comment} placeholder={t.approvals.comment} value={comment} onChange={(e) => setComment(e.target.value)} />
            <div className="row">
              <button className="primary" disabled={decide.isPending} onClick={() => { setErr(null); decide.mutate('approve'); }}>
                {t.approvals.approve}
              </button>
              <button
                disabled={decide.isPending}
                onClick={() => {
                  if (!comment.trim()) return setErr(t.approvals.commentRequired);
                  setErr(null);
                  decide.mutate('reject');
                }}
              >
                {t.approvals.reject}
              </button>
            </div>
            {err && <span className="field-error">{err}</span>}
            <ErrorBox error={decide.error} />
          </div>
        ) : (
          <>
            <Badge tone={a.status === 'APPROVED' || a.status === 'USED' ? 'ok' : 'bad'}>{a.status}</Badge>
            {a.comment && <div className="muted small">{a.comment}</div>}
          </>
        )}
      </td>
    </tr>
  );
}

export function ApprovalsPage() {
  const [status, setStatus] = useState<ApprovalStatus | ''>('PENDING');
  const q = useQuery({ queryKey: ['approvals', 'dpo', status], queryFn: () => api.get<Approval[]>(`/approvals${status ? `?status=${status}` : ''}`) });
  return (
    <Card
      title={t.approvals.title}
      actions={
        <select aria-label={t.app.status} value={status} onChange={(e) => setStatus(e.target.value as ApprovalStatus | '')}>
          <option value="PENDING">{t.approvals.pending}</option>
          <option value="">{t.approvals.all}</option>
          {(['APPROVED', 'REJECTED', 'USED', 'EXPIRED'] as const).map((s) => (
            <option key={s}>{s}</option>
          ))}
        </select>
      }
    >
      {q.isLoading && <Loading />}
      <ErrorBox error={q.error} />
      {q.data?.length === 0 && <p className="muted">{t.approvals.none}</p>}
      {!!q.data?.length && (
        <table>
          <thead>
            <tr>
              <th>{t.approvals.dataset}</th>
              <th>{t.approvals.sql}</th>
              <th>{t.approvals.cost}</th>
              <th>{t.approvals.remaining}</th>
              <th>{t.app.actions}</th>
            </tr>
          </thead>
          <tbody>
            {q.data.map((a) => (
              <Row key={a.id} a={a} canDecide />
            ))}
          </tbody>
        </table>
      )}
    </Card>
  );
}
