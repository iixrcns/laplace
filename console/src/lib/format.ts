import { microToEps, picoToDelta } from './units';
import type { Big } from './types';

export const eps = (v: Big | null | undefined) => (v === null || v === undefined ? '-' : microToEps(v));
export const delta = (v: Big | null | undefined) => (v === null || v === undefined ? '-' : picoToDelta(v));
export const dt = (s: string | null | undefined) => (s ? new Date(s).toLocaleString() : '-');

/** Detects {value, ci95} cells or parallel ci95 matrix and returns display parts. */
export function cellParts(cell: unknown, ci?: number | null): { value: string; ci?: string } {
  if (cell && typeof cell === 'object' && !Array.isArray(cell)) {
    const o = cell as Record<string, unknown>;
    const v = 'value' in o ? o.value : 'v' in o ? o.v : undefined;
    const c = o.ci95 ?? o.ci ?? ci;
    return { value: fmt(v), ci: c === undefined || c === null ? undefined : fmt(c) };
  }
  return { value: fmt(cell), ci: ci === undefined || ci === null ? undefined : fmt(ci) };
}

function fmt(v: unknown): string {
  if (v === null || v === undefined) return 'NULL';
  if (typeof v === 'number') return Number.isInteger(v) ? String(v) : v.toFixed(4).replace(/0+$/, '').replace(/\.$/, '');
  return String(v);
}
