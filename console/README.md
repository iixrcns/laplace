# LaplaceDB console

React + TypeScript (strict) + Vite, TanStack Query, React Router, Monaco (SQL), socket.io-client. Plain CSS, no UI library.
All UI strings are in `src/i18n/en.ts` (add `pl.ts` there later).

## Run

```bash
cd control-plane && npm run start          # port 3000, ENGINE_STUB=true (see control-plane/README.md)
cd console && npm install
cp .env.example .env                        # VITE_GRAFANA_URL, VITE_CONTROL_PLANE
npm run dev                                 # http://localhost:5173, proxies /api and /ws to the control plane
npm run build | npm run lint | npm test
```

## Demo data

```bash
set -a; . ../control-plane/.env; set +a     # provides ADMIN_EMAIL / ADMIN_PASSWORD (bootstrap admin)
npm run seed                                # = node scripts/seed-demo.mjs, idempotent
```

Creates org "Demo Hospital", users `owner@`, `analyst@`, `dpo@demo.laplacedb.local` (password `demo-password-123`,
override with `DEMO_PASSWORD`), dataset `hospital` (ε=10, δ=1e-5, policy that forces approval above ε=1), table
`visits` (CSV upload + schema + import) and a grant for the analyst. Admin = the bootstrap admin.
Env: `API_URL` (default http://localhost:3000), `DEMO_DOMAIN`.

## Notes

- Access token lives in memory; on 401 the client calls `/api/auth/refresh` once (httpOnly cookie), then logs out.
- ε/δ are converted with string-to-BigInt math (`src/lib/units.ts`), never floating multiplication.
- Monaco is lazy-loaded with the SQL grammar only (~2.8 MB chunk, only on the SQL console route).
