import type { ReactNode } from 'react';
import { cellParts, delta, eps } from '../lib/format';
import type { QueryError, QueryResult } from '../lib/api';
import type { Approval, Budget, ExplainResult } from '../lib/types';
import { Badge } from './common';
import { t } from '../i18n/en';

export function QueryErrorView({
  error,
  approval,
  onRunWithApproval,
}: {
  error: QueryError;
  approval?: Approval | null;
  onRunWithApproval?: () => void;
}) {
  const known = t.sql.errors[error.code];
  const isApproval = error.code === 'LDB03';
  // For LDB03 the control plane puts the approval id into `hint`; it is shown as the request id instead.
  const hint = isApproval ? undefined : error.hint;
  const status = approval?.status ?? 'PENDING';
  return (
    <div className={`alert ${isApproval ? 'alert-warn' : 'alert-error'}`} role="alert" data-code={error.code}>
      <div className="alert-title">
        <strong>{error.code}</strong> {known ?? t.sql.genericError}
      </div>
      <div>{error.message}</div>
      {hint && (
        <div className="hint">
          <strong>{t.sql.errorHint}:</strong> {hint}
        </div>
      )}
      {isApproval && (
        <div className="approval-box">
          <strong>{t.sql.approvalRequested}</strong>
          <div>
            {t.sql.approvalId}: <code>{error.approvalId ?? '-'}</code>
          </div>
          <div>
            {t.sql.approvalStatus}: <Badge tone={status === 'APPROVED' ? 'ok' : status === 'PENDING' ? 'warn' : 'bad'}>{status}</Badge>
          </div>
          {status === 'PENDING' && <div className="muted">{t.sql.approvalWaiting}</div>}
          {status === 'REJECTED' && approval?.comment && <div>{approval.comment}</div>}
          {status === 'APPROVED' && (
            <div className="row">
              <span>{t.sql.approvalApproved}</span>
              <button className="primary" onClick={onRunWithApproval}>
                {t.sql.runWithApproval}
              </button>
            </div>
          )}
        </div>
      )}
      {error.queryId && (
        <div className="muted small">
          {t.sql.queryId}: {error.queryId}
        </div>
      )}
    </div>
  );
}

/** CI95 half-width per result column, from the mechanisms (first mechanism of a column wins). */
export function columnCis(result: Pick<QueryResult, 'columns' | 'mechanisms'>): (number | undefined)[] {
  const out: (number | undefined)[] = result.columns.map(() => undefined);
  for (const m of result.mechanisms ?? []) {
    if (m.outputColumn >= 0 && m.outputColumn < out.length && out[m.outputColumn] === undefined) out[m.outputColumn] = m.ci95;
  }
  return out;
}

export function ResultTable({ result }: { result: QueryResult }) {
  const cis = columnCis(result);
  return (
    <div>
      <p className="muted">
        {t.sql.cost}: ε {eps(result.epsilonCostMicro)}, δ {delta(result.deltaCostPico)} · {result.durationMs} ms
      </p>
      {result.rows.length === 0 ? (
        <p className="muted">{t.sql.noRows}</p>
      ) : (
        <div className="scroll">
          <table className="result">
            <thead>
              <tr>
                {result.columns.map((c) => (
                  <th key={c}>{c}</th>
                ))}
              </tr>
            </thead>
            <tbody>
              {result.rows.map((row, r) => (
                <tr key={r}>
                  {row.map((cell, c) => {
                    const p = cellParts(cell, result.ci95?.[r]?.[c] ?? (cell === null ? undefined : cis[c]));
                    return (
                      <td key={c}>
                        {p.value}
                        {p.ci !== undefined && <span className="ci"> ± {p.ci}</span>}
                      </td>
                    );
                  })}
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      )}
    </div>
  );
}

export function ExplainView({ result, budget }: { result: ExplainResult; budget?: Budget }): ReactNode {
  const mechs = result.mechanisms ?? [];
  const cell = (v: unknown) => (v === undefined ? '-' : typeof v === 'number' && !Number.isInteger(v) ? String(Number(v.toPrecision(5))) : String(v));
  return (
    <div>
      <p>
        {t.sql.totalCost}: ε {eps(result.epsilonCostMicro)}, δ {delta(result.deltaCostPico)}
        {budget && (
          <>
            {' · '}
            {t.sql.remaining}: {eps(budget.epsilonRemainingMicro)}, {t.sql.remainingDelta}: {delta(budget.deltaRemainingPico)}
          </>
        )}
      </p>
      <p>
        <Badge tone={result.requiresApproval ? 'warn' : 'ok'}>{result.requiresApproval ? t.sql.requiresApproval : t.sql.noApproval}</Badge>
      </p>
      {!!result.selectionThreshold && (
        <p>
          {t.sql.threshold}: {result.selectionThreshold}
        </p>
      )}
      {mechs.length > 0 ? (
        <>
          <h4>{t.sql.mechanisms}</h4>
          <table>
            <thead>
              <tr>
                <th>{t.sql.mechanism}</th>
                <th>{t.sql.aggregate}</th>
                <th>{t.sql.sensitivity}</th>
                <th>ε</th>
                <th>δ</th>
                <th>{t.sql.noiseScale}</th>
                <th>{t.sql.ci}</th>
                <th>{t.sql.column}</th>
              </tr>
            </thead>
            <tbody>
              {mechs.map((m, i) => (
                <tr key={i}>
                  <td>{cell(m.mechanism)}</td>
                  <td>{cell(m.aggregate)}</td>
                  <td>{cell(m.sensitivity)}</td>
                  <td>{eps(m.epsilonMicro)}</td>
                  <td>{delta(m.deltaPico)}</td>
                  <td>{cell(m.noiseScale)}</td>
                  <td>{`± ${cell(m.ci95)}`}</td>
                  <td>{m.outputColumn >= 0 ? m.outputColumn + 1 : '-'}</td>
                </tr>
              ))}
            </tbody>
          </table>
        </>
      ) : (
        <p className="muted">{t.sql.noMechanisms}</p>
      )}
    </div>
  );
}
