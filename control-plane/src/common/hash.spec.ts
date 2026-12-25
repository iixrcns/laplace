import { createHash } from 'node:crypto';
import { API_TOKEN_PREFIX, generateApiToken, hashToken, uuidv7 } from './hash';

describe('API token generation and hashing', () => {
  it('has the ldb_ prefix and 32 random bytes in base64url', () => {
    const t = generateApiToken();
    expect(t.startsWith(API_TOKEN_PREFIX)).toBe(true);
    const body = t.slice(API_TOKEN_PREFIX.length);
    expect(body).toMatch(/^[A-Za-z0-9_-]{43}$/);
    expect(Buffer.from(body, 'base64url')).toHaveLength(32);
  });
  it('tokens are unique', () => {
    expect(new Set(Array.from({ length: 200 }, generateApiToken)).size).toBe(200);
  });
  it('stores sha256 of the whole token, never the token', () => {
    const t = generateApiToken();
    const h = hashToken(t);
    expect(Buffer.from(h).toString('hex')).toBe(createHash('sha256').update(t).digest('hex'));
    expect(Buffer.from(h).toString('utf8')).not.toContain(t);
    expect(hashToken(t)).toEqual(h);
    expect(hashToken(t + 'x')).not.toEqual(h);
  });
});

describe('uuidv7', () => {
  it('uuidv7 is well-formed and time-ordered', () => {
    const a = uuidv7();
    expect(a).toMatch(/^[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/);
    const t = Date.now();
    expect(parseInt(a.replace(/-/g, '').slice(0, 12), 16)).toBeGreaterThanOrEqual(t - 5);
  });
});
