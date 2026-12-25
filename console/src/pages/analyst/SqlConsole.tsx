import { useRef, useState } from 'react';
import { useSearchParams } from 'react-router-dom';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import Editor, { type OnMount } from '@monaco-editor/react';
import '../../lib/monaco';
import { api } from '../../lib/session';
import { Card, DatasetSelect, ErrorBox } from '../../components/common';
import { ExplainView, QueryErrorView, ResultTable } from '../../components/queryViews';
import { eps } from '../../lib/format';
import { epsToMicro, toApiInt } from '../../lib/units';
import { useWsEvent } from '../../lib/toasts';
import type { Approval, Budget, ExplainResult } from '../../lib/types';
import type { QueryOutcome } from '../../lib/api';
import { t } from '../../i18n/en';

const DEFAULT_SQL = 'SELECT COUNT(*) FROM my_table;';

export default function SqlConsolePage() {
  const [params, setParams] = useSearchParams();
  const dataset = params.get('dataset') ?? '';
  const qc = useQueryClient();
  const [sql, setSql] = useState(params.get('sql') ?? DEFAULT_SQL);
  const [epsS, setEpsS] = useState('');
  const [outcome, setOutcome] = useState<QueryOutcome | null>(null);
  const [ranSql, setRanSql] = useState('');
  const [explain, setExplain] = useState<ExplainResult | null>(null);
  const [epsErr, setEpsErr] = useState<string | null>(null);

  const budget = useQuery({ queryKey: ['budget', dataset], queryFn: () => api.get<Budget>(`/datasets/${dataset}/budget`), enabled: !!dataset });
  const approvals = useQuery({ queryKey: ['approvals', 'mine'], queryFn: () => api.get<Approval[]>('/approvals'), enabled: outcome?.kind === 'error' && outcome.code === 'LDB03' });
  useWsEvent('approval.decided', () => void qc.invalidateQueries({ queryKey: ['approvals'] }));

  const epsMicro = (): number | undefined | null => {
    setEpsErr(null);
    if (!epsS.trim()) return undefined;
    try {
      return toApiInt(epsToMicro(epsS));
    } catch (e) {
      setEpsErr(e instanceof Error ? e.message : String(e));
      return null;
    }
  };

  const run = useMutation({
    mutationFn: async (p: { approvalId?: string; sqlText?: string }) => {
      const em = epsMicro();
      if (em === null) return null;
      const text = p.sqlText ?? sql;
      setRanSql(text);
      return api.runQuery(dataset, text, em, p.approvalId);
    },
    onSuccess: (o) => {
      if (!o) return;
      setOutcome(o);
      setExplain(null);
      void qc.invalidateQueries({ queryKey: ['budget', dataset] });
      void qc.invalidateQueries({ queryKey: ['history'] });
    },
  });
  const est = useMutation({
    mutationFn: async () => {
      const em = epsMicro();
      if (em === null) return null;
      return api.post<ExplainResult>(`/datasets/${dataset}/explain`, { sql, ...(em ? { epsilonMicro: em } : {}) });
    },
    onSuccess: (r) => {
      if (!r) return;
      setExplain(r);
      setOutcome(null);
      void qc.invalidateQueries({ queryKey: ['budget', dataset] });
    },
  });

  const runRef = useRef<() => void>(() => undefined);
  runRef.current = () => {
    if (dataset && !run.isPending) run.mutate({});
  };
  const onMount: OnMount = (editor, monaco) => {
    editor.addCommand(monaco.KeyMod.CtrlCmd | monaco.KeyCode.Enter, () => runRef.current());
  };

  const approvalId = outcome?.kind === 'error' ? outcome.approvalId : undefined;
  const approval = approvalId ? approvals.data?.find((a) => a.id === approvalId) ?? null : null;

  return (
    <Card title={t.sql.title}>
      <div className="row wrap">
        <DatasetSelect
          value={dataset}
          onChange={(id) => {
            const p = new URLSearchParams(params);
            if (id) p.set('dataset', id);
            else p.delete('dataset');
            setParams(p);
            setOutcome(null);
            setExplain(null);
          }}
        />
        <label className="inline">
          {t.sql.epsilon}
          <input className="narrow" value={epsS} onChange={(e) => setEpsS(e.target.value)} placeholder={t.sql.epsilonHint} inputMode="decimal" />
        </label>
        <button className="primary" disabled={!dataset || run.isPending} onClick={() => run.mutate({})}>
          {run.isPending ? t.sql.running : t.sql.run}
        </button>
        <button disabled={!dataset || est.isPending} onClick={() => est.mutate()}>
          {t.sql.estimate}
        </button>
      </div>
      {epsErr && <p className="field-error">{epsErr}</p>}
      <div className="editor">
        <Editor
          height="220px"
          defaultLanguage="sql"
          value={sql}
          onChange={(v) => setSql(v ?? '')}
          onMount={onMount}
          options={{ minimap: { enabled: false }, fontSize: 14, scrollBeyondLastLine: false, automaticLayout: true }}
        />
      </div>
      {budget.data && (
        <p className="muted">
          {t.sql.remaining}: <strong>{eps(budget.data.epsilonRemainingMicro)}</strong>
        </p>
      )}
      <ErrorBox error={run.error ?? est.error ?? budget.error} />
      {explain && (
        <Card title={t.sql.estimate}>
          <ExplainView result={explain} budget={budget.data} />
        </Card>
      )}
      {outcome?.kind === 'error' && (
        <QueryErrorView
          error={outcome}
          approval={approval}
          onRunWithApproval={() => {
            // the approval is bound to the SQL that was sent when it was requested
            setSql(ranSql);
            run.mutate({ approvalId: outcome.approvalId, sqlText: ranSql });
          }}
        />
      )}
      {outcome?.kind === 'ok' && (
        <Card title={t.sql.result}>
          <ResultTable result={outcome.result} />
        </Card>
      )}
    </Card>
  );
}
