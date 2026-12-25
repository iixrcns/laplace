import { useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Card, ErrorBox, Loading } from '../../components/common';
import type { Dataset, Grant, OrgMember } from '../../lib/types';
import { t } from '../../i18n/en';

export function GrantsPanel({ dataset }: { dataset: Dataset }) {
  const qc = useQueryClient();
  const key = ['grants', dataset.id];
  const grants = useQuery({ queryKey: key, queryFn: () => api.get<Grant[]>(`/datasets/${dataset.id}/grants`) });
  // GET /orgs/:id/members is visible to OWNER, DPO and admin
  const members = useQuery({ queryKey: ['members', dataset.orgId], queryFn: () => api.get<OrgMember[]>(`/orgs/${dataset.orgId}/members`) });
  const analysts = (members.data ?? []).filter((m) => m.roles.includes('ANALYST') && !m.blocked);
  const label = (id: string) => members.data?.find((u) => u.userId === id)?.email ?? id;
  const granted = new Set(grants.data?.map((g) => g.userId));
  const candidates = analysts.filter((a) => !granted.has(a.userId));
  const [pick, setPick] = useState('');
  const [manual, setManual] = useState('');
  const refresh = () => void qc.invalidateQueries({ queryKey: key });
  const add = useMutation({ mutationFn: (userId: string) => api.post(`/datasets/${dataset.id}/grants`, { userId }), onSuccess: () => { setPick(''); setManual(''); refresh(); } });
  const del = useMutation({ mutationFn: (userId: string) => api.del(`/datasets/${dataset.id}/grants?userId=${userId}`), onSuccess: refresh });
  const target = pick || manual.trim();
  return (
    <Card title={t.grants.title}>
      {grants.isLoading && <Loading />}
      <ErrorBox error={grants.error ?? members.error ?? add.error ?? del.error} />
      {grants.data?.length === 0 && <p className="muted">{t.grants.none}</p>}
      {!!grants.data?.length && (
        <table>
          <thead>
            <tr>
              <th>{t.grants.email}</th>
              <th>{t.app.actions}</th>
            </tr>
          </thead>
          <tbody>
            {grants.data.map((g) => (
              <tr key={g.userId}>
                <td>{g.user.email}</td>
                <td>
                  <button onClick={() => del.mutate(g.userId)}>{t.grants.revoke}</button>
                </td>
              </tr>
            ))}
          </tbody>
        </table>
      )}
      <div className="row wrap">
        <select aria-label={t.grants.pick} value={pick} onChange={(e) => setPick(e.target.value)}>
          <option value="">{t.grants.pick}</option>
          {candidates.map((a) => (
            <option key={a.userId} value={a.userId}>
              {label(a.userId)}
            </option>
          ))}
        </select>
        <input placeholder="user id" aria-label="user id" value={manual} onChange={(e) => setManual(e.target.value)} />
        <button className="primary" disabled={!target || add.isPending} onClick={() => add.mutate(target)}>
          {t.grants.add}
        </button>
      </div>
    </Card>
  );
}
