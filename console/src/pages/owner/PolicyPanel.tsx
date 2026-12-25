import { useEffect, useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Card, ErrorBox, Loading } from '../../components/common';
import { useToast } from '../../lib/toasts';
import { epsToMicro, microToEps, toApiInt, UnitError } from '../../lib/units';
import type { Dataset, Policy } from '../../lib/types';
import { t } from '../../i18n/en';

export function PolicyPanel({ dataset }: { dataset: Dataset }) {
  const qc = useQueryClient();
  const toast = useToast();
  const q = useQuery({ queryKey: ['policy', dataset.id], queryFn: () => api.get<Policy>(`/datasets/${dataset.id}/policy`) });
  const [f, setF] = useState({ max: '', auto: '', def: '', groups: 1, rows: 10 });
  const [localError, setLocalError] = useState<string | null>(null);
  useEffect(() => {
    if (q.data) setF({ max: microToEps(q.data.maxEpsilonPerQuery), auto: microToEps(q.data.autoApproveEpsilon), def: microToEps(q.data.defaultEpsilonMicro), groups: q.data.defaultMaxGroups, rows: q.data.defaultMaxRows });
  }, [q.data]);

  const save = useMutation({
    mutationFn: () => {
      setLocalError(null);
      try {
        return api.put<Policy>(`/datasets/${dataset.id}/policy`, {
          maxEpsilonPerQuery: toApiInt(epsToMicro(f.max)),
          autoApproveEpsilon: toApiInt(epsToMicro(f.auto)),
          defaultEpsilonMicro: toApiInt(epsToMicro(f.def)),
          defaultMaxGroups: f.groups,
          defaultMaxRows: f.rows,
        });
      } catch (e) {
        const msg = e instanceof UnitError ? e.message : String(e);
        setLocalError(msg);
        return Promise.reject(new Error(msg));
      }
    },
    onSuccess: () => {
      toast.push('success', t.policy.saved);
      void qc.invalidateQueries({ queryKey: ['policy', dataset.id] });
    },
  });
  if (q.isLoading) return <Loading />;
  return (
    <Card title={`${t.detail.tabs.policy} (${t.policy.version} ${q.data?.version ?? '-'})`}>
      <form
        className="form"
        onSubmit={(e) => {
          e.preventDefault();
          save.mutate();
        }}
      >
        <label>
          {t.policy.maxEps}
          <input value={f.max} onChange={(e) => setF({ ...f, max: e.target.value })} inputMode="decimal" />
        </label>
        <label>
          {t.policy.autoEps}
          <input value={f.auto} onChange={(e) => setF({ ...f, auto: e.target.value })} inputMode="decimal" />
        </label>
        <label>
          {t.policy.defEps}
          <input value={f.def} onChange={(e) => setF({ ...f, def: e.target.value })} inputMode="decimal" />
        </label>
        <label>
          {t.policy.groups}
          <input type="number" min={1} value={f.groups} onChange={(e) => setF({ ...f, groups: Number(e.target.value) })} />
        </label>
        <label>
          {t.policy.rows}
          <input type="number" min={1} value={f.rows} onChange={(e) => setF({ ...f, rows: Number(e.target.value) })} />
        </label>
        <ErrorBox error={q.error ?? (localError ? null : save.error)} />
        {localError && <p className="field-error">{localError}</p>}
        <button className="primary" disabled={save.isPending}>
          {t.app.save}
        </button>
      </form>
    </Card>
  );
}
