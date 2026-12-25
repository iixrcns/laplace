import { useState } from 'react';
import { useParams } from 'react-router-dom';
import { useQuery } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Card, ErrorBox, Loading } from '../../components/common';
import { delta, eps } from '../../lib/format';
import type { Dataset } from '../../lib/types';
import { TablesPanel } from './TablesPanel';
import { PolicyPanel } from './PolicyPanel';
import { GrantsPanel } from './GrantsPanel';
import { BudgetPanel } from './BudgetPanel';
import { t } from '../../i18n/en';

type Tab = keyof typeof t.detail.tabs;

export function DatasetDetailPage() {
  const { id = '' } = useParams();
  const [tab, setTab] = useState<Tab>('tables');
  const q = useQuery({ queryKey: ['dataset', id], queryFn: () => api.get<Dataset>(`/datasets/${id}`) });
  if (q.isLoading) return <Loading />;
  if (q.error || !q.data) return <ErrorBox error={q.error} />;
  const d = q.data;
  return (
    <>
      <Card title={d.name}>
        <dl className="kv">
          <dt>{t.datasets.privacyUnit}</dt>
          <dd>{d.privacyUnit}</dd>
          <dt>{t.datasets.epsilon}</dt>
          <dd>{eps(d.epsilonTotalMicro)}</dd>
          <dt>{t.datasets.delta}</dt>
          <dd>{delta(d.deltaTotalPico)}</dd>
          <dt>{t.datasets.shards}</dt>
          <dd>{d.shardCount}</dd>
          <dt>{t.datasets.wizard.granularity}</dt>
          <dd>{String(d.floatGranularity)}</dd>
        </dl>
      </Card>
      <div className="tabs" role="tablist">
        {(Object.keys(t.detail.tabs) as Tab[]).map((k) => (
          <button key={k} role="tab" aria-selected={tab === k} className={tab === k ? 'active' : ''} onClick={() => setTab(k)}>
            {t.detail.tabs[k]}
          </button>
        ))}
      </div>
      {tab === 'tables' && <TablesPanel dataset={d} />}
      {tab === 'policy' && <PolicyPanel dataset={d} />}
      {tab === 'grants' && <GrantsPanel dataset={d} />}
      {tab === 'budget' && <BudgetPanel dataset={d} />}
    </>
  );
}
