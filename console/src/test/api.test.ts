import { ApiClient, ApiError } from '../lib/api';

const json = (status: number, body: unknown) => new Response(JSON.stringify(body), { status, headers: { 'Content-Type': 'application/json' } });

function setup(handler: (url: string, init: RequestInit) => Response | Promise<Response>) {
  let token: string | null = 'old';
  const onLogout = vi.fn();
  const fetchFn = vi.fn((url: RequestInfo | URL, init?: RequestInit) => Promise.resolve(handler(String(url), init ?? {})));
  const client = new ApiClient({ fetchFn: fetchFn as unknown as typeof fetch, getToken: () => token, setToken: (t) => (token = t), onLogout });
  return { client, fetchFn, onLogout, token: () => token };
}

describe('ApiClient refresh logic', () => {
  it('sends the bearer token', async () => {
    const { client, fetchFn } = setup(() => json(200, { ok: 1 }));
    await client.get('/x');
    const headers = new Headers((fetchFn.mock.calls[0][1] as RequestInit).headers);
    expect(headers.get('Authorization')).toBe('Bearer old');
  });

  it('refreshes once on 401 and retries the request', async () => {
    let calls = 0;
    const { client, fetchFn, token, onLogout } = setup((url, init) => {
      if (url.endsWith('/auth/refresh')) return json(200, { accessToken: 'new' });
      calls++;
      return new Headers(init.headers).get('Authorization') === 'Bearer new' ? json(200, { v: calls }) : json(401, { message: 'expired' });
    });
    await expect(client.get('/datasets')).resolves.toEqual({ v: 2 });
    expect(token()).toBe('new');
    expect(fetchFn.mock.calls.filter((c) => String(c[0]).endsWith('/auth/refresh'))).toHaveLength(1);
    expect(onLogout).not.toHaveBeenCalled();
  });

  it('shares a single refresh between concurrent requests', async () => {
    const { client, fetchFn } = setup((url, init) => {
      if (url.endsWith('/auth/refresh')) return json(200, { accessToken: 'new' });
      return new Headers(init.headers).get('Authorization') === 'Bearer new' ? json(200, {}) : json(401, {});
    });
    await Promise.all([client.get('/a'), client.get('/b'), client.get('/c')]);
    expect(fetchFn.mock.calls.filter((c) => String(c[0]).endsWith('/auth/refresh'))).toHaveLength(1);
  });

  it('logs out when refresh fails', async () => {
    const { client, onLogout, token } = setup((url) => (url.endsWith('/auth/refresh') ? json(401, {}) : json(401, { message: 'expired' })));
    await expect(client.get('/datasets')).rejects.toBeInstanceOf(ApiError);
    expect(onLogout).toHaveBeenCalledTimes(1);
    expect(token()).toBeNull();
  });

  it('does not loop when the retry is still 401', async () => {
    const { client, fetchFn, onLogout } = setup((url) => (url.endsWith('/auth/refresh') ? json(200, { accessToken: 'new' }) : json(401, {})));
    await expect(client.get('/datasets')).rejects.toBeInstanceOf(ApiError);
    // original + refresh + one retry
    expect(fetchFn).toHaveBeenCalledTimes(3);
    expect(onLogout).not.toHaveBeenCalled();
  });

  it('does not refresh for non-auth errors', async () => {
    const { client, fetchFn } = setup(() => json(403, { message: 'insufficient role' }));
    await expect(client.get('/x')).rejects.toMatchObject({ status: 403, message: 'insufficient role' });
    expect(fetchFn).toHaveBeenCalledTimes(1);
  });
});
