import { useState } from 'react';
import { Link } from 'react-router-dom';
import { useQuery } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Card, ErrorBox, Loading, useOrgDatasets } from '../../components/common';
import { delta, eps } from '../../lib/format';
import type { Table } from '../../lib/types';
import { t } from '../../i18n/en';

function Schema({ datasetId }: { datasetId: string }) {
  const q = useQuery({ queryKey: ['tables', datasetId], queryFn: () => api.get<Table[]>(`/datasets/${datasetId}/tables`) });
  if (q.isLoading) return <Loading />;
  return (
    <>
      <ErrorBox error={q.error} />
      {q.data?.map((tb) => (
        <div key={tb.id}>
          <h4>{tb.name}</h4>
          <table>
            <thead>
              <tr>
                <th>{t.tables.column}</th>
                <th>{t.tables.type}</th>
                <th>{t.explore.bounds}</th>
                <th>{t.explore.domain}</th>
              </tr>
            </thead>
            <tbody>
              {tb.columns.map((c) => (
                <tr key={c.name}>
                  <td>
                    {c.name} {c.isPrivacyUnit && <span className="badge badge-neutral">{t.tables.pu}</span>}
                  </td>
                  <td>{c.type}</td>
                  <td>{c.lowerBound !== null || c.upperBound !== null ? `[${c.lowerBound ?? ''}, ${c.upperBound ?? ''}]` : ''}</td>
                  <td>{Array.isArray(c.publicDomain) ? c.publicDomain.join(', ') : ''}</td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      ))}
    </>
  );
}

export function ExplorePage() {
  const q = useOrgDatasets();
  const [open, setOpen] = useState<string | null>(null);
  return (
    <Card title={t.explore.title}>
      {q.isLoading && <Loading />}
      <ErrorBox error={q.error} />
      {q.data?.length === 0 && <p className="muted">{t.datasets.empty}</p>}
      {q.data?.map((d) => (
        <Card
          key={d.id}
          title={d.name}
          actions={
            <>
              <button onClick={() => setOpen(open === d.id ? null : d.id)}>{t.explore.schema}</button>
              <Link className="btn primary" to={`/console?dataset=${d.id}`}>
                {t.explore.openConsole}
              </Link>
            </>
          }
        >
          <p className="muted">
            {t.datasets.privacyUnit}: {d.privacyUnit} · ε {eps(d.epsilonTotalMicro)} · δ {delta(d.deltaTotalPico)}
          </p>
          {open === d.id && <Schema datasetId={d.id} />}
        </Card>
      ))}
    </Card>
  );
}
