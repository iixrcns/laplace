import { useState, type FormEvent } from 'react';
import { useAuth } from '../lib/auth';
import { ErrorBox } from '../components/common';
import { t } from '../i18n/en';

export function LoginPage() {
  const { login } = useAuth();
  const [email, setEmail] = useState('');
  const [password, setPassword] = useState('');
  const [error, setError] = useState<unknown>(null);
  const [busy, setBusy] = useState(false);

  async function submit(e: FormEvent) {
    e.preventDefault();
    setBusy(true);
    setError(null);
    try {
      await login(email, password);
    } catch (err) {
      setError(err);
    } finally {
      setBusy(false);
    }
  }
  return (
    <div className="login">
      <form className="card" onSubmit={(e) => void submit(e)}>
        <h1>{t.login.title}</h1>
        <label>
          {t.login.email}
          <input type="email" value={email} onChange={(e) => setEmail(e.target.value)} required autoFocus />
        </label>
        <label>
          {t.login.password}
          <input type="password" value={password} onChange={(e) => setPassword(e.target.value)} required />
        </label>
        <ErrorBox error={error} />
        <button className="primary" disabled={busy}>
          {t.login.submit}
        </button>
      </form>
    </div>
  );
}
