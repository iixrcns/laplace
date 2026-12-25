import { Link } from 'react-router-dom';
import { Card, ErrorBox, Loading, useOrgDatasets } from '../../components/common';
import { delta, eps } from '../../lib/format';
import { t } from '../../i18n/en';

export function DatasetsPage() {
  const q = useOrgDatasets();
  return (
    <Card title={t.datasets.title} actions={<Link className="btn primary" to="/datasets/new">{t.datasets.new}</Link>}>
      {q.isLoading && <Loading />}
      <ErrorBox error={q.error} />
      {q.data && q.data.length === 0 && <p className="muted">{t.datasets.empty}</p>}
      {q.data && q.data.length > 0 && (
        <table>
          <thead>
            <tr>
              <th>{t.app.name}</th>
              <th>{t.datasets.privacyUnit}</th>
              <th>{t.datasets.epsilon}</th>
              <th>{t.datasets.delta}</th>
              <th>{t.datasets.shards}</th>
              <th>{t.app.status}</th>
            </tr>
          </thead>
          <tbody>
            {q.data.map((d) => (
              <tr key={d.id}>
                <td>
                  <Link to={`/datasets/${d.id}`}>{d.name}</Link>
                </td>
                <td>{d.privacyUnit}</td>
                <td>{eps(d.epsilonTotalMicro)}</td>
                <td>{delta(d.deltaTotalPico)}</td>
                <td>{d.shardCount}</td>
                <td>{d.status}</td>
              </tr>
            ))}
          </tbody>
        </table>
      )}
    </Card>
  );
}
