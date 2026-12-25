import { useState } from 'react';
import { useNavigate } from 'react-router-dom';
import { useMutation, useQueryClient } from '@tanstack/react-query';
import { api } from '../../lib/session';
import { useAuth } from '../../lib/auth';
import { Card, ErrorBox } from '../../components/common';
import { deltaToPico, epsToMicro, toApiInt, UnitError } from '../../lib/units';
import type { Dataset } from '../../lib/types';
import { t } from '../../i18n/en';

const NAME_RE = /^[a-z][a-z0-9_]{0,62}$/;

function tryConvert(fn: () => bigint): { value?: bigint; error?: string } {
  try {
    return { value: fn() };
  } catch (e) {
    return { error: e instanceof UnitError ? e.message : String(e) };
  }
}

export function CreateDatasetPage() {
  const { orgId } = useAuth();
  const nav = useNavigate();
  const qc = useQueryClient();
  const [step, setStep] = useState(0);
  const [name, setName] = useState('');
  const [pu, setPu] = useState('');
  const [epsS, setEpsS] = useState('10');
  const [deltaS, setDeltaS] = useState('0.00001');
  const [shards, setShards] = useState(1);
  const [gran, setGran] = useState('');

  const e = tryConvert(() => {
    const v = epsToMicro(epsS);
    if (v <= 0n) throw new UnitError('ε must be positive');
    return v;
  });
  const d = tryConvert(() => deltaToPico(deltaS));
  const nameOk = NAME_RE.test(name) && pu.trim().length > 0;
  const budgetOk = e.value !== undefined && d.value !== undefined && shards >= 1 && shards <= 1024;

  const create = useMutation({
    mutationFn: () =>
      api.post<Dataset>('/datasets', {
        orgId,
        name,
        privacyUnit: pu.trim(),
        epsilonTotalMicro: toApiInt(e.value!),
        deltaTotalPico: toApiInt(d.value!),
        shardCount: shards,
        ...(gran.trim() ? { floatGranularity: Number(gran) } : {}),
      }),
    onSuccess: (ds) => {
      void qc.invalidateQueries({ queryKey: ['datasets'] });
      nav(`/datasets/${ds.id}`);
    },
  });

  return (
    <Card title={t.datasets.wizard.title}>
      <ol className="steps">
        {[t.datasets.wizard.step1, t.datasets.wizard.step2, t.datasets.wizard.step3].map((s, i) => (
          <li key={s} className={i === step ? 'active' : i < step ? 'done' : ''}>
            {s}
          </li>
        ))}
      </ol>
      {step === 0 && (
        <div className="form">
          <label>
            {t.datasets.wizard.name}
            <input value={name} onChange={(ev) => setName(ev.target.value)} />
          </label>
          {name && !NAME_RE.test(name) && <p className="field-error">{t.datasets.wizard.invalidName}</p>}
          <label>
            {t.datasets.wizard.privacyUnit}
            <input value={pu} onChange={(ev) => setPu(ev.target.value)} />
          </label>
        </div>
      )}
      {step === 1 && (
        <div className="form">
          <label>
            {t.datasets.wizard.epsilon}
            <input value={epsS} onChange={(ev) => setEpsS(ev.target.value)} inputMode="decimal" />
          </label>
          {e.error && <p className="field-error">{e.error}</p>}
          {e.value !== undefined && <p className="muted small">{t.datasets.wizard.micro}: {e.value.toString()} μ</p>}
          <label>
            {t.datasets.wizard.delta}
            <input value={deltaS} onChange={(ev) => setDeltaS(ev.target.value)} inputMode="decimal" />
          </label>
          {d.error && <p className="field-error">{d.error}</p>}
          {d.value !== undefined && <p className="muted small">{t.datasets.wizard.micro}: {d.value.toString()} p</p>}
          <label>
            {t.datasets.wizard.shards}
            <input type="number" min={1} max={1024} value={shards} onChange={(ev) => setShards(Number(ev.target.value))} />
          </label>
          <label>
            {t.datasets.wizard.granularity} ({t.app.optional})
            <input value={gran} onChange={(ev) => setGran(ev.target.value)} placeholder="0.01" inputMode="decimal" />
          </label>
        </div>
      )}
      {step === 2 && (
        <dl className="kv">
          <dt>{t.app.name}</dt>
          <dd>{name}</dd>
          <dt>{t.datasets.privacyUnit}</dt>
          <dd>{pu}</dd>
          <dt>{t.datasets.epsilon}</dt>
          <dd>
            {epsS} ({e.value?.toString()} μ)
          </dd>
          <dt>{t.datasets.delta}</dt>
          <dd>
            {deltaS} ({d.value?.toString()} p)
          </dd>
          <dt>{t.datasets.shards}</dt>
          <dd>{shards}</dd>
        </dl>
      )}
      <ErrorBox error={create.error} />
      <div className="row">
        {step > 0 && <button onClick={() => setStep(step - 1)}>{t.app.back}</button>}
        {step < 2 && (
          <button className="primary" disabled={step === 0 ? !nameOk : !budgetOk} onClick={() => setStep(step + 1)}>
            {t.app.next}
          </button>
        )}
        {step === 2 && (
          <button className="primary" disabled={create.isPending || !nameOk || !budgetOk} onClick={() => create.mutate()}>
            {t.app.create}
          </button>
        )}
      </div>
    </Card>
  );
}
