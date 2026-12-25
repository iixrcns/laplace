import { useState } from 'react';
import { Link } from 'react-router-dom';
import { useQuery } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Badge, Card, DatasetSelect, ErrorBox, Loading, useOrgDatasets } from '../../components/common';
import { dt, eps } from '../../lib/format';
import type { QueryLogRow } from '../../lib/types';
import { t } from '../../i18n/en';

export function HistoryPage() {
  const [dataset, setDataset] = useState('');
  const ds = useOrgDatasets();
  const q = useQuery({
    queryKey: ['history', dataset],
    queryFn: () => api.get<QueryLogRow[]>(`/queries?mine=true${dataset ? `&dataset=${dataset}` : ''}`),
  });
  const rows = q.data?.filter((r) => (ds.data ? ds.data.some((d) => d.id === r.datasetId) : true));
  const name = (id: string) => ds.data?.find((d) => d.id === id)?.name ?? id.slice(0, 8);
  return (
    <Card title={t.history.title} actions={<DatasetSelect value={dataset} onChange={setDataset} />}>
      {q.isLoading && <Loading />}
      <ErrorBox error={q.error} />
      {rows?.length === 0 && <p className="muted">{t.app.none}</p>}
      {!!rows?.length && (
        <table>
          <thead>
            <tr>
              <th>{t.history.when}</th>
              <th>{t.history.dataset}</th>
              <th>{t.history.sql}</th>
              <th>{t.app.status}</th>
              <th>{t.history.cost}</th>
              <th>{t.history.duration}</th>
              <th />
            </tr>
          </thead>
          <tbody>
            {rows.map((r) => (
              <tr key={r.id}>
                <td>{dt(r.createdAt)}</td>
                <td>{name(r.datasetId)}</td>
                <td>
                  <code className="sql-cell">{r.sqlText}</code>
                </td>
                <td>
                  <Badge tone={r.status === 'OK' ? 'ok' : 'bad'}>{r.errorCode ?? r.status}</Badge>
                </td>
                <td>{eps(r.epsilonCostMicro)}</td>
                <td>{r.durationMs ?? '-'}</td>
                <td>
                  <Link to={`/console?dataset=${r.datasetId}&sql=${encodeURIComponent(r.sqlText)}`}>{t.history.reuse}</Link>
                </td>
              </tr>
            ))}
          </tbody>
        </table>
      )}
    </Card>
  );
}
