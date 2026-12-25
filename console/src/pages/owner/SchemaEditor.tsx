import { useState } from 'react';
import { useMutation } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { ErrorBox } from '../../components/common';
import { COLUMN_TYPES, type Column, type ColumnType, type Table } from '../../lib/types';
import { t } from '../../i18n/en';

export interface ColumnDraft {
  name: string;
  type: ColumnType;
  isPrivacyUnit: boolean;
  lower: string;
  upper: string;
  domain: string;
}

const isNumeric = (ty: ColumnType) => ty === 'INT64' || ty === 'FLOAT64';

export function toDraft(c: Column): ColumnDraft {
  return {
    name: c.name,
    type: c.type,
    isPrivacyUnit: c.isPrivacyUnit,
    lower: c.lowerBound ?? '',
    upper: c.upperBound ?? '',
    domain: Array.isArray(c.publicDomain) ? c.publicDomain.join(', ') : '',
  };
}

/** Builds the PUT /tables/:id/schema payload from the editor state. */
export function toPayload(drafts: ColumnDraft[]) {
  return {
    columns: drafts.map((d) => ({
      name: d.name,
      type: d.type,
      isPrivacyUnit: d.isPrivacyUnit,
      ...(isNumeric(d.type) && d.lower.trim() !== '' ? { lowerBound: d.lower.trim() } : {}),
      ...(isNumeric(d.type) && d.upper.trim() !== '' ? { upperBound: d.upper.trim() } : {}),
      ...(d.type === 'STRING' && d.domain.trim() !== ''
        ? { publicDomain: d.domain.split(',').map((s) => s.trim()).filter((s) => s !== '') }
        : {}),
    })),
  };
}

export function SchemaEditor({ table, onSaved }: { table: Table; onSaved: () => void }) {
  const [cols, setCols] = useState<ColumnDraft[]>(() => table.columns.map(toDraft));
  const save = useMutation({
    mutationFn: () => api.put(`/tables/${table.id}/schema`, toPayload(cols)),
    onSuccess: onSaved,
  });
  const patch = (i: number, p: Partial<ColumnDraft>) => setCols((l) => l.map((c, j) => (j === i ? { ...c, ...p } : c)));
  const locked = table.importStatus === 'RUNNING';
  return (
    <div>
      <h3>{t.tables.schema}</h3>
      <table className="schema">
        <thead>
          <tr>
            <th>{t.tables.column}</th>
            <th>{t.tables.type}</th>
            <th>{t.tables.pu}</th>
            <th>{t.tables.lower}</th>
            <th>{t.tables.upper}</th>
            <th>{t.tables.domain}</th>
          </tr>
        </thead>
        <tbody>
          {cols.map((c, i) => (
            <tr key={c.name}>
              <td>{c.name}</td>
              <td>
                <select aria-label={`${t.tables.type} ${c.name}`} value={c.type} onChange={(e) => patch(i, { type: e.target.value as ColumnType })} disabled={locked}>
                  {COLUMN_TYPES.map((ty) => (
                    <option key={ty}>{ty}</option>
                  ))}
                </select>
              </td>
              <td>
                <input
                  type="checkbox"
                  aria-label={`${t.tables.pu} ${c.name}`}
                  checked={c.isPrivacyUnit}
                  disabled={locked}
                  onChange={(e) => setCols((l) => l.map((x, j) => ({ ...x, isPrivacyUnit: j === i ? e.target.checked : false })))}
                />
              </td>
              <td>
                {isNumeric(c.type) && <input aria-label={`${t.tables.lower} ${c.name}`} className="narrow" value={c.lower} onChange={(e) => patch(i, { lower: e.target.value })} inputMode="decimal" />}
              </td>
              <td>
                {isNumeric(c.type) && <input aria-label={`${t.tables.upper} ${c.name}`} className="narrow" value={c.upper} onChange={(e) => patch(i, { upper: e.target.value })} inputMode="decimal" />}
              </td>
              <td>{c.type === 'STRING' && <input aria-label={`${t.tables.domain} ${c.name}`} value={c.domain} onChange={(e) => patch(i, { domain: e.target.value })} />}</td>
            </tr>
          ))}
        </tbody>
      </table>
      <ErrorBox error={save.error} />
      <div className="row">
        <button disabled={save.isPending || locked} onClick={() => save.mutate()}>
          {t.tables.saveSchema}
        </button>
      </div>
    </div>
  );
}
