/**
 * Privacy budgets as text <-> scaled integers: epsilon x10^6, delta x10^12.
 * Works on the decimal string with BigInt. Floats would round, and a budget must be exact.
 */
export const EPS_DECIMALS = 6;
export const DELTA_DECIMALS = 12;

const DECIMAL_RE = /^(\d+)(?:\.(\d+))?$|^\.(\d+)$/;
const EXP_RE = /^(\d+(?:\.\d+)?|\.\d+)[eE]([+-]?\d+)$/;

/** Expand "1e-5" style input to plain decimal notation. Returns null when the shape is invalid. */
function expandExponent(input: string): string | null {
  const m = EXP_RE.exec(input);
  if (!m) return input;
  const exp = Number(m[2]);
  if (!Number.isInteger(exp) || Math.abs(exp) > 40) return null;
  const mant = m[1].startsWith('.') ? '0' + m[1] : m[1];
  const [ip, fp = ''] = mant.split('.');
  const digits = ip + fp;
  const pointPos = ip.length + exp;
  if (pointPos <= 0) return '0.' + '0'.repeat(-pointPos) + digits;
  if (pointPos >= digits.length) return digits + '0'.repeat(pointPos - digits.length);
  return digits.slice(0, pointPos) + '.' + digits.slice(pointPos);
}

export class UnitError extends Error {}

/**
 * Parses a non-negative decimal string into an integer scaled by 10^decimals.
 * Throws UnitError on anything else, including extra digits. We don't round silently.
 */
export function parseScaled(input: string, decimals: number): bigint {
  const raw = input.trim().replace(',', '.');
  const expanded = expandExponent(raw);
  if (expanded === null || !DECIMAL_RE.test(expanded)) throw new UnitError('not a non-negative decimal number');
  const m = DECIMAL_RE.exec(expanded)!;
  const intPart = m[1] ?? '0';
  const frac = m[2] ?? m[3] ?? '';
  const trimmedFrac = frac.replace(/0+$/, '');
  if (trimmedFrac.length > decimals) throw new UnitError(`at most ${decimals} decimal places are supported`);
  const padded = trimmedFrac.padEnd(decimals, '0');
  return BigInt(intPart + padded);
}

/** Formats a scaled integer back to a decimal string without trailing zeros. */
export function formatScaled(value: bigint | number | string, decimals: number): string {
  let v = typeof value === 'bigint' ? value : BigInt(value);
  const neg = v < 0n;
  if (neg) v = -v;
  const s = v.toString().padStart(decimals + 1, '0');
  const ip = s.slice(0, s.length - decimals);
  const fp = s.slice(s.length - decimals).replace(/0+$/, '');
  return (neg ? '-' : '') + ip + (fp ? '.' + fp : '');
}

export const epsToMicro = (s: string) => parseScaled(s, EPS_DECIMALS);
export const deltaToPico = (s: string) => parseScaled(s, DELTA_DECIMALS);
export const microToEps = (v: bigint | number | string) => formatScaled(v, EPS_DECIMALS);
export const picoToDelta = (v: bigint | number | string) => formatScaled(v, DELTA_DECIMALS);

/** The control plane accepts integers as JSON numbers; refuse anything above 2^53-1. */
export function toApiInt(v: bigint): number {
  if (v > BigInt(Number.MAX_SAFE_INTEGER)) throw new UnitError('value too large');
  return Number(v);
}
