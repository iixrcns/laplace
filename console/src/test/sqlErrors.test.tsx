import { render, screen } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { ApiClient } from '../lib/api';
import { QueryErrorView, ResultTable, ExplainView, columnCis } from '../components/queryViews';
import { fromHistory } from '../pages/owner/BudgetPanel';
import { connectionString } from '../pages/analyst/Tokens';
import type { Approval } from '../lib/types';

const json = (status: number, body: unknown) => new Response(JSON.stringify(body), { status, headers: { 'Content-Type': 'application/json' } });

function client(res: Response) {
  const fetchFn = vi.fn().mockResolvedValue(res);
  return { c: new ApiClient({ fetchFn: fetchFn as unknown as typeof fetch, getToken: () => 't', setToken: () => undefined, onLogout: () => undefined }), fetchFn };
}

describe('SQL console error rendering', () => {
  it('renders LDB01 with its hint (HTTP 422 from the control plane)', async () => {
    const { c } = client(json(422, { code: 'LDB01', message: 'SELECT * is not allowed', hint: 'Use aggregates such as COUNT(*)', queryId: 'q1' }));
    const o = await c.runQuery('d1', 'SELECT * FROM visits');
    expect(o.kind).toBe('error');
    if (o.kind !== 'error') return;
    render(<QueryErrorView error={o} />);
    expect(screen.getByRole('alert')).toHaveAttribute('data-code', 'LDB01');
    expect(screen.getByText('LDB01')).toBeInTheDocument();
    expect(screen.getByText('SELECT * is not allowed')).toBeInTheDocument();
    expect(screen.getByText(/Use aggregates such as COUNT/)).toBeInTheDocument();
  });

  it.each([
    ['LDB02', 'Privacy budget exhausted'],
    ['LDB04', 'ε too large for this policy'],
    ['LDB05', 'Approval invalid'],
  ])('renders %s', async (code, title) => {
    const { c } = client(json(422, { code, message: 'engine message', hint: 'a hint' }));
    const o = await c.runQuery('d1', 'SELECT 1');
    if (o.kind !== 'error') throw new Error('expected error');
    render(<QueryErrorView error={o} />);
    expect(screen.getByText(code)).toBeInTheDocument();
    expect(screen.getByText(new RegExp(title))).toBeInTheDocument();
    expect(screen.getByText(/a hint/)).toBeInTheDocument();
  });

  it('treats HTTP 202 LDB03 as an approval request, not as success', async () => {
    const { c, fetchFn } = client(json(202, { code: 'LDB03', message: 'approval required', hint: 'ap-1', approvalId: 'ap-1', queryId: 'q2' }));
    const o = await c.runQuery('d1', 'SELECT COUNT(*) FROM t', 2_000_000);
    expect(fetchFn.mock.calls[0][1].body).toBe(JSON.stringify({ sql: 'SELECT COUNT(*) FROM t', epsilonMicro: 2_000_000 }));
    expect(o).toMatchObject({ kind: 'error', code: 'LDB03', approvalId: 'ap-1' });
    if (o.kind !== 'error') return;
    render(<QueryErrorView error={o} />);
    expect(screen.getByText('Approval requested')).toBeInTheDocument();
    expect(screen.getByText('ap-1')).toBeInTheDocument();
    expect(screen.getByText('PENDING')).toBeInTheDocument();
    expect(screen.queryByText('Run with approval')).not.toBeInTheDocument();
    // approval id is not duplicated as a "hint"
    expect(screen.queryByText(/Hint/)).not.toBeInTheDocument();
  });

  it('offers "Run with approval" once approved and re-sends with the approval id', async () => {
    const approval = { id: 'ap-1', status: 'APPROVED' } as Approval;
    const onRun = vi.fn();
    render(<QueryErrorView error={{ code: 'LDB03', message: 'approval required', approvalId: 'ap-1' }} approval={approval} onRunWithApproval={onRun} />);
    await userEvent.click(screen.getByRole('button', { name: 'Run with approval' }));
    expect(onRun).toHaveBeenCalled();

    const { c, fetchFn } = client(json(200, { queryId: 'q3', status: 'OK', columns: ['count'], rows: [[41]], epsilonCostMicro: 2_000_000, deltaCostPico: 0, durationMs: 3 }));
    const o = await c.runQuery('d1', 'SELECT COUNT(*) FROM t', 2_000_000, 'ap-1');
    expect(JSON.parse(fetchFn.mock.calls[0][1].body)).toEqual({ sql: 'SELECT COUNT(*) FROM t', epsilonMicro: 2_000_000, approvalId: 'ap-1' });
    expect(o.kind).toBe('ok');
  });

  it('shows rejection state and syntax errors', async () => {
    render(<QueryErrorView error={{ code: 'LDB03', message: 'x', approvalId: 'a' }} approval={{ id: 'a', status: 'REJECTED', comment: 'too risky' } as Approval} />);
    expect(screen.getByText('REJECTED')).toBeInTheDocument();
    expect(screen.getByText('too risky')).toBeInTheDocument();

    const { c } = client(json(400, { code: '42601', message: 'syntax error', hint: 'only SELECT is supported' }));
    const o = await c.runQuery('d1', 'DROP TABLE x');
    if (o.kind !== 'error') throw new Error('expected error');
    expect(o.status).toBe(400);
    expect(o.code).toBe('42601');
  });

  it('maps validation errors without a code', async () => {
    const { c } = client(json(400, { statusCode: 400, message: ['sql must be a string'], error: 'Bad Request' }));
    const o = await c.runQuery('d1', '');
    expect(o).toMatchObject({ kind: 'error', code: 'HTTP400', message: 'sql must be a string' });
  });
});

describe('result and estimate rendering', () => {
  it('shows ± CI95 where provided', () => {
    render(
      <ResultTable
        result={{ queryId: 'q', status: 'OK', columns: ['dept', 'count'], rows: [['cardio', 120], ['neuro', { value: 80, ci95: 12 }]], ci95: [[null, 15], [null, null]], epsilonCostMicro: 1_000_000, deltaCostPico: 0, durationMs: 4 }}
      />,
    );
    expect(screen.getByText('cardio')).toBeInTheDocument();
    expect(screen.getByText('± 15')).toBeInTheDocument();
    expect(screen.getByText('± 12')).toBeInTheDocument();
  });

  it('shows ± per column taken from mechanisms[].outputColumn', () => {
    render(
      <ResultTable
        result={{
          queryId: 'q', status: 'OK', columns: ['dept', 'n', 'total'], rows: [['cardio', 120, 9.5], ['neuro', 80, null]],
          mechanisms: [
            { mechanism: 'discrete laplace', aggregate: 'count(*)', sensitivity: 1, epsilonMicro: 500_000, deltaPico: 0, noiseScale: 2, ci95: 6, outputColumn: 1 },
            { mechanism: 'discrete laplace', aggregate: 'sum(x)', sensitivity: 5, epsilonMicro: 500_000, deltaPico: 0, noiseScale: 10, ci95: 29.9573, outputColumn: 2 },
            { mechanism: 'laplace threshold', aggregate: 'dept', sensitivity: 1, epsilonMicro: 0, deltaPico: 0, noiseScale: 0, ci95: 99, outputColumn: -1 },
          ],
          epsilonCostMicro: 1_000_000, deltaCostPico: 0, durationMs: 4,
        }}
      />,
    );
    expect(screen.getAllByText('± 6')).toHaveLength(2); // both rows of column n
    expect(screen.getByText('± 29.9573')).toBeInTheDocument(); // only the non-NULL cell of column total
    expect(screen.queryByText('± 99')).not.toBeInTheDocument(); // outputColumn -1 is not attached to a column
    expect(screen.getByText('cardio').closest('td')).not.toHaveTextContent('±');
  });

  it('columnCis maps outputColumn to column index', () => {
    expect(columnCis({ columns: ['a', 'b'], mechanisms: [{ outputColumn: 1, ci95: 3 } as never] })).toEqual([undefined, 3]);
    expect(columnCis({ columns: ['a'] })).toEqual([undefined]);
  });

  it('renders the mechanisms table, threshold and remaining budget', () => {
    render(
      <ExplainView
        result={{
          epsilonCostMicro: 500_000, deltaCostPico: 0, requiresApproval: false, selectionThreshold: 17,
          mechanisms: [{ mechanism: 'DLap', aggregate: 'COUNT', sensitivity: 1, epsilonMicro: 500_000, deltaPico: 0, noiseScale: 2, ci95: 6, outputColumn: 0 }],
        }}
        budget={{ epsilonTotalMicro: 10_000_000, epsilonSpentMicro: 1_000_000, deltaTotalPico: 0, deltaSpentPico: 0, epsilonRemainingMicro: 9_000_000, deltaRemainingPico: 0 }}
      />,
    );
    expect(screen.getByText('DLap')).toBeInTheDocument();
    expect(screen.getByText('COUNT')).toBeInTheDocument();
    expect(screen.getByText('± 6')).toBeInTheDocument();
    expect(screen.getByText(/Remaining ε: 9/)).toBeInTheDocument();
    expect(screen.getByText(/threshold τ: 17/)).toBeInTheDocument();
  });

  it('says so when there are no mechanisms', () => {
    render(<ExplainView result={{ epsilonCostMicro: 100_000, deltaCostPico: 0, requiresApproval: true, mechanisms: [] }} />);
    expect(screen.getByText('No noise mechanisms.')).toBeInTheDocument();
    expect(screen.getByText('This query requires DPO approval.')).toBeInTheDocument();
  });
});

describe('budget history and connection string', () => {
  it('maps the history endpoint to chart points', () => {
    const pts = fromHistory({ bucket: 'hour', points: [{ ts: '2026-12-08T10:00:00Z', queries: 2, epsilonMicro: 3, epsilonSpentMicro: 3 }, { ts: '2026-12-08T11:00:00Z', queries: 1, epsilonMicro: 2, epsilonSpentMicro: '5' }] });
    // hourly: start of the first hour at 0, then the totals at the end of each hour
    expect(pts.map((p) => p.v)).toEqual([0, 3, 5]);
    expect(pts.map((p) => p.t)).toEqual([Date.parse('2026-12-08T10:00:00Z'), Date.parse('2026-12-08T11:00:00Z'), Date.parse('2026-12-08T12:00:00Z')]);
    const one = fromHistory({ bucket: 'hour', points: [{ ts: '2026-12-08T10:00:00Z', queries: 4, epsilonMicro: 7, epsilonSpentMicro: 7 }] });
    expect(one).toHaveLength(2);
    expect(one[1].t - one[0].t).toBe(3_600_000);
    const q = fromHistory({ bucket: 'query', points: [{ ts: '2026-12-08T10:05:00Z', queries: 1, epsilonMicro: 2, epsilonSpentMicro: 2 }] });
    expect(q).toEqual([{ t: Date.parse('2026-12-08T10:05:00Z'), v: 2 }]);
    expect(fromHistory(undefined)).toEqual([]);
  });

  it('builds the psql string from the server-provided host and port', () => {
    expect(connectionString('ldb_x', 'patients', 'engine.example', 6000)).toBe('psql "host=engine.example port=6000 dbname=patients user=analyst password=ldb_x sslmode=prefer"');
    expect(connectionString('t', 'd')).toContain('port=5433');
  });
});
