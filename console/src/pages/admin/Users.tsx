import { useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Badge, Card, ErrorBox, Loading } from '../../components/common';
import { dt } from '../../lib/format';
import type { UserRow } from '../../lib/types';
import { t } from '../../i18n/en';

export function UsersPage() {
  const qc = useQueryClient();
  const q = useQuery({ queryKey: ['users'], queryFn: () => api.get<UserRow[]>('/users') });
  const [email, setEmail] = useState('');
  const [password, setPassword] = useState('');
  const [isAdmin, setIsAdmin] = useState(false);
  const refresh = () => void qc.invalidateQueries({ queryKey: ['users'] });
  const create = useMutation({
    mutationFn: () => api.post('/users', { email, password, isAdmin }),
    onSuccess: () => {
      setEmail('');
      setPassword('');
      setIsAdmin(false);
      refresh();
    },
  });
  const block = useMutation({ mutationFn: (u: UserRow) => api.patch(`/users/${u.id}/block`, { blocked: !u.blockedAt }), onSuccess: refresh });
  return (
    <>
      <Card title={t.admin.newUser}>
        <form
          className="row wrap"
          onSubmit={(e) => {
            e.preventDefault();
            create.mutate();
          }}
        >
          <label>
            {t.admin.email}
            <input type="email" value={email} onChange={(e) => setEmail(e.target.value)} required />
          </label>
          <label>
            {t.admin.password}
            <input type="password" minLength={12} value={password} onChange={(e) => setPassword(e.target.value)} required />
          </label>
          <label className="inline">
            <input type="checkbox" checked={isAdmin} onChange={(e) => setIsAdmin(e.target.checked)} />
            {t.admin.isAdmin}
          </label>
          <button className="primary" disabled={create.isPending}>
            {t.app.create}
          </button>
        </form>
        <ErrorBox error={create.error} />
      </Card>
      <Card title={t.admin.users}>
        {q.isLoading && <Loading />}
        <ErrorBox error={q.error ?? block.error} />
        {!!q.data?.length && (
          <table>
            <thead>
              <tr>
                <th>{t.admin.email}</th>
                <th>{t.app.created}</th>
                <th>{t.app.status}</th>
                <th />
              </tr>
            </thead>
            <tbody>
              {q.data.map((u) => (
                <tr key={u.id}>
                  <td>
                    {u.email} {u.isAdmin && <Badge>{t.admin.admin}</Badge>}
                  </td>
                  <td>{dt(u.createdAt)}</td>
                  <td>{u.blockedAt ? <Badge tone="bad">{t.admin.blocked}</Badge> : <Badge tone="ok">{t.tokens.active}</Badge>}</td>
                  <td>
                    <button onClick={() => block.mutate(u)}>{u.blockedAt ? t.admin.unblock : t.admin.block}</button>
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        )}
      </Card>
    </>
  );
}
