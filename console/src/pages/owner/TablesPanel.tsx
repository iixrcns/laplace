import { useRef, useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { Badge, Card, ErrorBox, Loading } from '../../components/common';
import { useToast, useWsEvent } from '../../lib/toasts';
import type { Dataset, Table } from '../../lib/types';
import { SchemaEditor } from './SchemaEditor';
import { t } from '../../i18n/en';

export function TablesPanel({ dataset }: { dataset: Dataset }) {
  const qc = useQueryClient();
  const toast = useToast();
  const key = ['tables', dataset.id];
  const tables = useQuery({ queryKey: key, queryFn: () => api.get<Table[]>(`/datasets/${dataset.id}/tables`) });
  const [progress, setProgress] = useState<Record<string, string>>({});
  useWsEvent('import.progress', (e) => {
    if (e.datasetId === dataset.id) setProgress((p) => ({ ...p, [e.table]: e.rows ? `${e.state} (${e.rows})` : e.state }));
  });

  return (
    <>
      <UploadForm datasetId={dataset.id} onDone={() => void qc.invalidateQueries({ queryKey: key })} />
      {tables.isLoading && <Loading />}
      <ErrorBox error={tables.error} />
      {tables.data?.length === 0 && <p className="muted">{t.tables.noTables}</p>}
      {tables.data?.map((tb) => (
        <TableCard key={tb.id} table={tb} progress={progress[tb.name]} onChanged={() => void qc.invalidateQueries({ queryKey: key })} toast={toast.push} />
      ))}
    </>
  );
}

function UploadForm({ datasetId, onDone }: { datasetId: string; onDone: () => void }) {
  const [name, setName] = useState('');
  const file = useRef<HTMLInputElement>(null);
  const m = useMutation({
    mutationFn: async () => {
      const f = file.current?.files?.[0];
      if (!f) throw new Error(t.tables.file);
      const { uploadUrl, sourceUri } = await api.post<{ uploadUrl: string; sourceUri: string }>(`/datasets/${datasetId}/upload-url`);
      await api.upload(uploadUrl, f);
      return api.post<Table>(`/datasets/${datasetId}/tables`, { name, sourceUri });
    },
    onSuccess: () => {
      setName('');
      if (file.current) file.current.value = '';
      onDone();
    },
  });
  return (
    <Card title={t.tables.upload}>
      <form
        className="row wrap"
        onSubmit={(e) => {
          e.preventDefault();
          m.mutate();
        }}
      >
        <label>
          {t.tables.tableName}
          <input value={name} onChange={(e) => setName(e.target.value)} pattern="[a-z][a-z0-9_]{0,62}" required />
        </label>
        <label>
          {t.tables.file}
          <input ref={file} type="file" accept=".csv,text/csv" required />
        </label>
        <button className="primary" disabled={m.isPending}>
          {m.isPending ? t.tables.uploading : t.tables.uploadStart}
        </button>
      </form>
      <ErrorBox error={m.error} />
    </Card>
  );
}

function TableCard({ table, progress, onChanged, toast }: { table: Table; progress?: string; onChanged: () => void; toast: (k: 'info' | 'success' | 'error', s: string) => void }) {
  // the CSV source is stored by the control plane (dataset_table.source_uri)
  const sourceUri = table.sourceUri;
  const imp = useMutation({
    mutationFn: () => api.post(`/tables/${table.id}/import`, {}),
    onSuccess: onChanged,
  });
  const reupload = useMutation({
    mutationFn: async (f: File) => {
      const { uploadUrl, sourceUri: uri } = await api.post<{ uploadUrl: string; sourceUri: string }>(`/datasets/${table.datasetId}/upload-url`);
      await api.upload(uploadUrl, f);
      await api.post(`/tables/${table.id}/import`, { sourceUri: uri });
    },
    onSuccess: onChanged,
  });
  const state = progress ?? table.importStatus;
  const tone = state.startsWith('DONE') ? 'ok' : state.startsWith('FAILED') ? 'bad' : state.startsWith('RUNNING') ? 'warn' : 'neutral';
  return (
    <Card
      title={table.name}
      actions={
        <>
          <span>{t.tables.importState}:</span> <Badge tone={tone}>{state}</Badge>
          {table.rowCount !== undefined && table.rowCount !== null && (
            <span className="muted">
              {t.tables.rows}: {String(table.rowCount)}
            </span>
          )}
        </>
      }
    >
      <SchemaEditor table={table} onSaved={() => { toast('success', t.tables.schemaSaved); onChanged(); }} />
      <div className="row">
        {sourceUri ? (
          <button className="primary" disabled={imp.isPending || table.importStatus === 'RUNNING'} onClick={() => imp.mutate()}>
            {t.tables.import}
          </button>
        ) : (
          <>
            <span className="muted">{t.tables.needSource}</span>
            <input type="file" accept=".csv,text/csv" aria-label={t.tables.reupload} onChange={(e) => e.target.files?.[0] && reupload.mutate(e.target.files[0])} />
          </>
        )}
      </div>
      <ErrorBox error={imp.error ?? reupload.error} />
    </Card>
  );
}
