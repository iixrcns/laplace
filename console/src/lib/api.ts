import type { Mechanism } from './types';

/**
 * Small fetch client for the control plane (/api).
 * The access token stays in memory. On 401 we call POST /api/auth/refresh (httpOnly cookie) once,
 * share that call between all waiting requests and retry. If the refresh fails, you're logged out.
 */
export class ApiError extends Error {
  constructor(
    public status: number,
    public body: unknown,
    message: string,
  ) {
    super(message);
  }
  get code(): string | undefined {
    const b = this.body as { code?: unknown } | null;
    return typeof b?.code === 'string' ? b.code : undefined;
  }
}

export interface ApiClientOptions {
  baseUrl?: string;
  fetchFn?: typeof fetch;
  getToken: () => string | null;
  setToken: (t: string | null) => void;
  onLogout: () => void;
}

export function errorMessage(body: unknown, fallback: string): string {
  const b = body as { message?: unknown } | null;
  if (Array.isArray(b?.message)) return b.message.join('; ');
  if (typeof b?.message === 'string') return b.message;
  return fallback;
}

export class ApiClient {
  private refreshing: Promise<boolean> | null = null;
  private baseUrl: string;

  constructor(private opts: ApiClientOptions) {
    this.baseUrl = opts.baseUrl ?? '/api';
  }

  private f(input: string, init?: RequestInit) {
    return (this.opts.fetchFn ?? fetch)(input, init);
  }

  /** Single-flight refresh. Resolves true when a new access token was stored. */
  refresh(): Promise<boolean> {
    this.refreshing ??= (async () => {
      try {
        const res = await this.f(`${this.baseUrl}/auth/refresh`, { method: 'POST', credentials: 'include' });
        if (!res.ok) return false;
        const body = (await res.json()) as { accessToken?: string };
        if (!body.accessToken) return false;
        this.opts.setToken(body.accessToken);
        return true;
      } catch {
        return false;
      }
    })().finally(() => {
      this.refreshing = null;
    });
    return this.refreshing;
  }

  /** Low-level request with auth + one refresh retry. Returns the raw Response (2xx only). */
  async raw(path: string, init: RequestInit = {}, retry = true): Promise<Response> {
    const headers = new Headers(init.headers);
    const token = this.opts.getToken();
    if (token) headers.set('Authorization', `Bearer ${token}`);
    const res = await this.f(path.startsWith('http') || path.startsWith('/') ? path : `${this.baseUrl}${path}`, {
      ...init,
      headers,
      credentials: 'include',
    });
    if (res.status === 401 && retry && !path.includes('/auth/')) {
      if (await this.refresh()) return this.raw(path, init, false);
      this.opts.setToken(null);
      this.opts.onLogout();
    }
    if (!res.ok) {
      let body: unknown = null;
      try {
        body = await res.json();
      } catch {
        /* no body */
      }
      throw new ApiError(res.status, body, errorMessage(body, `HTTP ${res.status}`));
    }
    return res;
  }

  private url(path: string) {
    return `${this.baseUrl}${path}`;
  }

  async json<T>(method: string, path: string, body?: unknown): Promise<T> {
    const res = await this.raw(this.url(path), {
      method,
      ...(body !== undefined ? { headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) } : {}),
    });
    if (res.status === 204) return undefined as T;
    const text = await res.text();
    return (text ? JSON.parse(text) : undefined) as T;
  }

  get = <T>(path: string) => this.json<T>('GET', path);
  post = <T>(path: string, body?: unknown) => this.json<T>('POST', path, body ?? {});
  put = <T>(path: string, body?: unknown) => this.json<T>('PUT', path, body);
  patch = <T>(path: string, body?: unknown) => this.json<T>('PATCH', path, body);
  del = <T>(path: string) => this.json<T>('DELETE', path);

  async text(path: string): Promise<string> {
    return (await this.raw(this.url(path))).text();
  }

  /** PUT a file to a path returned by upload-url (already contains /api). */
  async upload(uploadUrl: string, file: Blob): Promise<void> {
    await this.raw(uploadUrl, { method: 'PUT', body: file, headers: { 'Content-Type': 'text/csv' } });
  }

  // auth
  async login(email: string, password: string) {
    const res = await this.f(this.url('/auth/login'), {
      method: 'POST',
      credentials: 'include',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ email, password }),
    });
    const body = await res.json().catch(() => null);
    if (!res.ok) throw new ApiError(res.status, body, errorMessage(body, 'Login failed'));
    const b = body as { accessToken: string };
    this.opts.setToken(b.accessToken);
    return b;
  }

  async logout() {
    try {
      await this.f(this.url('/auth/logout'), { method: 'POST', credentials: 'include' });
    } finally {
      this.opts.setToken(null);
    }
  }

  // queries
  /**
   * Runs or explains a query. LDB03 comes back as HTTP 202 and other LDB errors as 4xx, so both are
   * turned into a QueryOutcome here.
   */
  async runQuery(datasetId: string, sql: string, epsilonMicro?: number, approvalId?: string): Promise<QueryOutcome> {
    const body = { sql, ...(epsilonMicro ? { epsilonMicro } : {}), ...(approvalId ? { approvalId } : {}) };
    try {
      const res = await this.raw(this.url(`/datasets/${datasetId}/query`), {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(body),
      });
      const data = (await res.json()) as Record<string, unknown>;
      if (res.status === 202 || typeof data.code === 'string') return { kind: 'error', status: res.status, ...toQueryError(data) };
      return { kind: 'ok', result: data as unknown as QueryResult };
    } catch (e) {
      if (e instanceof ApiError) return { kind: 'error', status: e.status, ...toQueryError((e.body as Record<string, unknown>) ?? {}, e.message) };
      throw e;
    }
  }
}

export interface QueryResult {
  queryId: string;
  status: 'OK';
  columns: string[];
  columnTypes?: string[];
  /** plain values */
  rows: unknown[][];
  /** per-column noise: the mechanism with outputColumn === column index gives the ± CI95 */
  mechanisms?: Mechanism[];
  /** optional parallel matrix of CI95 half-widths (null where not provided) */
  ci95?: (number | null)[][];
  epsilonCostMicro: number | string;
  deltaCostPico: number | string;
  epsilonRemainingMicro?: number | string;
  notices?: string[];
  durationMs: number;
}

export interface QueryError {
  code: string;
  message: string;
  hint?: string;
  approvalId?: string;
  queryId?: string;
}
export type QueryOutcome = { kind: 'ok'; result: QueryResult } | ({ kind: 'error'; status: number } & QueryError);

function toQueryError(b: Record<string, unknown>, fallback = 'Query failed'): QueryError {
  const str = (v: unknown) => (typeof v === 'string' ? v : undefined);
  return {
    code: str(b.code) ?? (typeof b.statusCode === 'number' ? `HTTP${b.statusCode}` : 'ERROR'),
    message: errorMessage(b, fallback),
    hint: str(b.hint),
    approvalId: str(b.approvalId),
    queryId: str(b.queryId),
  };
}
