import { useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { useAuth } from '../../lib/auth';
import { Card, ErrorBox, Loading } from '../../components/common';
import type { Org, UserRow } from '../../lib/types';
import type { OrgRole } from '../../lib/roles';
import { t } from '../../i18n/en';

const ROLES: OrgRole[] = ['OWNER', 'ANALYST', 'DPO'];

function OrgCard({ org, users }: { org: Org; users: UserRow[] }) {
  const qc = useQueryClient();
  const [userId, setUserId] = useState('');
  const [role, setRole] = useState<OrgRole>('ANALYST');
  const refresh = () => void qc.invalidateQueries({ queryKey: ['orgs'] });
  const add = useMutation({ mutationFn: () => api.post(`/orgs/${org.id}/members`, { userId, role }), onSuccess: refresh });
  const remove = useMutation({ mutationFn: (m: { userId: string; role: OrgRole }) => api.del(`/orgs/${org.id}/members/${m.userId}?role=${m.role}`), onSuccess: refresh });
  const email = (id: string) => users.find((u) => u.id === id)?.email ?? id;
  return (
    <Card title={org.name}>
      <h4>{t.admin.members}</h4>
      {org.memberships.length === 0 && <p className="muted">{t.app.none}</p>}
      <ul className="plain">
        {org.memberships.map((m) => (
          <li key={m.userId + m.role} className="row">
            <span>{email(m.userId)}</span>
            <span className="badge badge-neutral">{t.roles[m.role]}</span>
            <button onClick={() => remove.mutate(m)}>{t.admin.remove}</button>
          </li>
        ))}
      </ul>
      <div className="row wrap">
        <select aria-label={t.admin.user} value={userId} onChange={(e) => setUserId(e.target.value)}>
          <option value="">{t.admin.user}</option>
          {users.map((u) => (
            <option key={u.id} value={u.id}>
              {u.email}
            </option>
          ))}
        </select>
        <select aria-label={t.admin.role} value={role} onChange={(e) => setRole(e.target.value as OrgRole)}>
          {ROLES.map((r) => (
            <option key={r} value={r}>
              {t.roles[r]}
            </option>
          ))}
        </select>
        <button className="primary" disabled={!userId || add.isPending} onClick={() => add.mutate()}>
          {t.admin.addMember}
        </button>
      </div>
      <ErrorBox error={add.error ?? remove.error} />
    </Card>
  );
}

export function OrgsPage() {
  const qc = useQueryClient();
  const { orgs } = useAuth();
  const q = useQuery({ queryKey: ['orgs'], queryFn: () => api.get<Org[]>('/orgs'), initialData: orgs.length ? orgs : undefined, staleTime: 0 });
  const users = useQuery({ queryKey: ['users'], queryFn: () => api.get<UserRow[]>('/users') });
  const [name, setName] = useState('');
  const create = useMutation({
    mutationFn: () => api.post('/orgs', { name }),
    onSuccess: () => {
      setName('');
      void qc.invalidateQueries({ queryKey: ['orgs'] });
    },
  });
  return (
    <>
      <Card title={t.admin.newOrg}>
        <form
          className="row"
          onSubmit={(e) => {
            e.preventDefault();
            create.mutate();
          }}
        >
          <input aria-label={t.app.name} value={name} onChange={(e) => setName(e.target.value)} required />
          <button className="primary" disabled={create.isPending}>
            {t.app.create}
          </button>
        </form>
        <ErrorBox error={create.error} />
      </Card>
      {q.isLoading && <Loading />}
      <ErrorBox error={q.error ?? users.error} />
      {q.data?.map((o) => <OrgCard key={o.id} org={o} users={users.data ?? []} />)}
    </>
  );
}
