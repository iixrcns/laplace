import { createHash, randomBytes } from 'node:crypto';

export type Bytes = Uint8Array<ArrayBuffer>;

export const toHex = (b: Uint8Array): string => Buffer.from(b).toString('hex');

/** Plain Uint8Array (ArrayBuffer-backed) so it type-checks as a Prisma `Bytes` value. */
export function sha256(data: string | Uint8Array): Bytes {
  return new Uint8Array(createHash('sha256').update(data).digest());
}

/** Hash used for API tokens and refresh tokens: only this is stored. */
export function hashToken(token: string): Bytes {
  return sha256(token);
}

export const API_TOKEN_PREFIX = 'ldb_';

/** `ldb_` + 32 random bytes, base64url. Shown to the user exactly once. */
export function generateApiToken(): string {
  return API_TOKEN_PREFIX + randomBytes(32).toString('base64url');
}

export function generateRefreshToken(): string {
  return randomBytes(32).toString('base64url');
}

/** UUIDv7 (time-ordered), used as query id. */
export function uuidv7(): string {
  const b = randomBytes(16);
  const ts = BigInt(Date.now());
  for (let i = 0; i < 6; i++) b[i] = Number((ts >> BigInt(8 * (5 - i))) & 0xffn);
  b[6] = (b[6] & 0x0f) | 0x70;
  b[8] = (b[8] & 0x3f) | 0x80;
  const h = b.toString('hex');
  return `${h.slice(0, 8)}-${h.slice(8, 12)}-${h.slice(12, 16)}-${h.slice(16, 20)}-${h.slice(20)}`;
}
