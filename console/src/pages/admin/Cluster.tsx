import { useQuery } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Badge, Card, ErrorBox, Loading } from '../../components/common';
import type { ClusterStatus } from '../../lib/types';
import { t } from '../../i18n/en';

export function ClusterPage() {
  const q = useQuery({ queryKey: ['cluster'], queryFn: () => api.get<ClusterStatus>('/cluster'), refetchInterval: 10_000 });
  const grafana = import.meta.env.VITE_GRAFANA_URL;
  return (
    <Card
      title={t.admin.cluster}
      actions={
        grafana ? (
          <a className="btn" href={grafana} target="_blank" rel="noreferrer">
            {t.admin.grafana}
          </a>
        ) : (
          <span className="muted small">{t.admin.noGrafana}</span>
        )
      }
    >
      {q.isLoading && <Loading />}
      <ErrorBox error={q.error} />
      {!!q.data?.nodes.length && (
        <table>
          <thead>
            <tr>
              <th>{t.admin.node}</th>
              <th>{t.admin.address}</th>
              <th>{t.admin.state}</th>
              <th>{t.admin.shards}</th>
            </tr>
          </thead>
          <tbody>
            {q.data.nodes.map((n) => (
              <tr key={n.id}>
                <td>{n.id}</td>
                <td>{n.address}</td>
                <td>
                  <Badge tone={n.state === 'UP' ? 'ok' : n.state === 'DEGRADED' ? 'warn' : 'bad'}>{n.state}</Badge>
                </td>
                <td>{n.shards.join(', ')}</td>
              </tr>
            ))}
          </tbody>
        </table>
      )}
    </Card>
  );
}
