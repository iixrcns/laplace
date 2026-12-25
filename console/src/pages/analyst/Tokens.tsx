import { useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Badge, Card, CopyButton, ErrorBox, Loading, useOrgDatasets } from '../../components/common';
import { dt } from '../../lib/format';
import type { ApiTokenRow, AppConfig } from '../../lib/types';
import { t } from '../../i18n/en';

interface Created {
  id: string;
  name: string;
  expiresAt: string;
  token: string;
}

export function connectionString(token: string, dbname: string, host = 'localhost', port = 5433) {
  return `psql "host=${host} port=${port} dbname=${dbname} user=analyst password=${token} sslmode=prefer"`;
}

export function TokensPage() {
  const qc = useQueryClient();
  const ds = useOrgDatasets();
  const cfg = useQuery({ queryKey: ['config'], queryFn: () => api.get<AppConfig>('/config'), staleTime: Infinity });
  const q = useQuery({ queryKey: ['tokens'], queryFn: () => api.get<ApiTokenRow[]>('/tokens') });
  const [name, setName] = useState('');
  const [days, setDays] = useState(90);
  const [created, setCreated] = useState<Created | null>(null);
  const refresh = () => void qc.invalidateQueries({ queryKey: ['tokens'] });
  const create = useMutation({
    mutationFn: () => api.post<Created>('/tokens', { name, expiresInDays: days }),
    onSuccess: (c) => {
      setCreated(c);
      setName('');
      refresh();
    },
  });
  const revoke = useMutation({ mutationFn: (id: string) => api.del(`/tokens/${id}`), onSuccess: refresh });
  const conn = created ? connectionString(created.token, ds.data?.[0]?.name ?? 'dataset', cfg.data?.enginePgHost, cfg.data?.enginePgPort) : '';
  return (
    <>
      <Card title={t.tokens.new}>
        <form
          className="row wrap"
          onSubmit={(e) => {
            e.preventDefault();
            create.mutate();
          }}
        >
          <label>
            {t.tokens.name}
            <input value={name} onChange={(e) => setName(e.target.value)} required />
          </label>
          <label>
            {t.tokens.expires}
            <input type="number" min={1} max={365} value={days} onChange={(e) => setDays(Number(e.target.value))} />
          </label>
          <button className="primary" disabled={create.isPending}>
            {t.app.create}
          </button>
        </form>
        <ErrorBox error={create.error} />
        {created && (
          <div className="alert alert-warn" role="alert">
            <p>{t.tokens.showOnce}</p>
            <div className="row">
              <code className="token">{created.token}</code>
              <CopyButton text={created.token} />
            </div>
            <p>{t.tokens.connection}</p>
            <div className="row">
              <code className="token">{conn}</code>
              <CopyButton text={conn} />
            </div>
            <p className="muted small">{t.tokens.connectionNote}</p>
            <button onClick={() => setCreated(null)}>{t.toast.close}</button>
          </div>
        )}
      </Card>
      <Card title={t.tokens.title}>
        {q.isLoading && <Loading />}
        <ErrorBox error={q.error ?? revoke.error} />
        {q.data?.length === 0 && <p className="muted">{t.tokens.none}</p>}
        {!!q.data?.length && (
          <table>
            <thead>
              <tr>
                <th>{t.app.name}</th>
                <th>{t.app.created}</th>
                <th>{t.tokens.expiresAt}</th>
                <th>{t.app.status}</th>
                <th />
              </tr>
            </thead>
            <tbody>
              {q.data.map((r) => (
                <tr key={r.id}>
                  <td>{r.name}</td>
                  <td>{dt(r.createdAt)}</td>
                  <td>{dt(r.expiresAt)}</td>
                  <td>{r.revokedAt ? <Badge tone="bad">{t.tokens.revoked}</Badge> : <Badge tone="ok">{t.tokens.active}</Badge>}</td>
                  <td>{!r.revokedAt && <button onClick={() => revoke.mutate(r.id)}>{t.tokens.revoke}</button>}</td>
                </tr>
              ))}
            </tbody>
          </table>
        )}
      </Card>
    </>
  );
}
