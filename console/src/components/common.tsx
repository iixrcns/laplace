import type { ReactNode } from 'react';
import { useQuery } from '@tanstack/react-query';
import { ApiError } from '../lib/api';
import { api } from '../lib/session';
import { useAuth } from '../lib/auth';
import { t } from '../i18n/en';
import type { Dataset } from '../lib/types';

export function ErrorBox({ error }: { error: unknown }) {
  if (!error) return null;
  const msg = error instanceof ApiError ? error.message : error instanceof Error ? error.message : t.app.error;
  return (
    <div className="alert alert-error" role="alert">
      {msg}
    </div>
  );
}

export function Loading() {
  return <p className="muted">{t.app.loading}</p>;
}

export function Card({ title, children, actions }: { title?: ReactNode; children: ReactNode; actions?: ReactNode }) {
  return (
    <section className="card">
      {(title || actions) && (
        <header className="card-head">
          {title && <h2>{title}</h2>}
          {actions && <div className="row">{actions}</div>}
        </header>
      )}
      {children}
    </section>
  );
}

export function Badge({ children, tone = 'neutral' }: { children: ReactNode; tone?: 'neutral' | 'ok' | 'warn' | 'bad' }) {
  return <span className={`badge badge-${tone}`}>{children}</span>;
}

/** Datasets visible to the caller in the selected org. */
export function useOrgDatasets() {
  const { orgId } = useAuth();
  return useQuery({
    queryKey: ['datasets'],
    queryFn: () => api.get<Dataset[]>('/datasets'),
    select: (d) => d.filter((x) => x.orgId === orgId),
  });
}

export function DatasetSelect({ value, onChange }: { value: string; onChange: (id: string) => void }) {
  const q = useOrgDatasets();
  return (
    <select aria-label={t.sql.dataset} value={value} onChange={(e) => onChange(e.target.value)}>
      <option value="">{t.sql.pickDataset}</option>
      {q.data?.map((d) => (
        <option key={d.id} value={d.id}>
          {d.name}
        </option>
      ))}
    </select>
  );
}

export function CopyButton({ text }: { text: string }) {
  return (
    <button
      type="button"
      onClick={() => {
        void navigator.clipboard?.writeText(text);
      }}
    >
      {t.app.copy}
    </button>
  );
}
