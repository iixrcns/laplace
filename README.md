# LaplaceDB

A SQL engine that answers questions about people without giving any single person away.

Say a hospital wants to let analysts look at its visits table. Hiding the names isn't enough: ask a few clever questions and you can still work out who is who. LaplaceDB lets analysts write normal SQL, from `psql` or a web console, but every answer comes back with a bit of random noise, and every query costs part of a privacy budget. When the budget runs out, the answers stop.

```
hospital=> SET laplace.epsilon = 0.1;
hospital=> SELECT dept, COUNT(*) FROM visits GROUP BY dept;
NOTICE:  count(*) [count]: ±90 (95%), ε=0.100000
NOTICE:  spent ε=0.100000, remaining ε=4.300000
    dept    | count
------------+-------
 cardiology |    62
 neurology  |   103
 oncology   |    72
 pediatrics |    85

hospital=> SELECT * FROM visits;
ERROR:  LDB01: SELECT * would reveal individual records
```

The maths behind it is called differential privacy. This is my student project at DSW in Wrocław, and it's still being worked on.

![Approval queue in the console](docs/demo-screenshots/01-console-approvals.jpg)

## Try it

You need Docker with compose, and Node.js for the demo data.

```bash
deploy/scripts/demo.sh
```

The script builds and starts everything, loads a demo hospital and prints a `psql` command with a working token. The console is then at http://localhost:18080 and Grafana at http://localhost:13001. Passwords in `deploy/.env.example` are for your own machine only.

To throw it all away: `docker compose -f deploy/docker-compose.yml down -v`

## How it works

```mermaid
flowchart LR
  A[psql] --> C[Coordinator, C++]
  B[Web console, React] --> P[Control plane, NestJS] --> C
  C --> W1[Worker] & W2[Worker]
  P --> DB[(PostgreSQL)]
```

The coordinator speaks the PostgreSQL protocol, so ordinary clients just connect. It parses the query, checks it against the privacy rules and works out the price. An expensive query waits until a data protection officer approves it in the console. Workers scan their shards and limit how much one person can affect the result, then the coordinator merges the parts and adds the noise.

Order matters here. The cost is written to disk before the answer leaves the engine, so killing the server doesn't win anyone a free query. And the noise is sampled with integers only, because ordinary floating point can leak what it's supposed to hide.

The code lives in four places: `engine/` is the C++26 engine, `control-plane/` handles users, policies, approvals and the audit log, `console/` is the web UI, and `deploy/` has Docker, Terraform for Azure, Kubernetes manifests and monitoring.

## How fast is it

On one small Azure VM (4 vCPU, 1 million rows, about 100 thousand patients) it does roughly 10 queries per second. p95 stays under 2 seconds up to about 16 clients at once, and after that the CPU is simply full.

The first load test was more interesting than the final number. Every query took about 50 ms longer than it should have, because the thread watching for cancelled calls slept and the call waited for it to wake up. Fixing that took local throughput from 73 to about 246 queries per second. That run used a small, easy dataset, so don't compare it with the Azure one.

## What it doesn't do

It's read-only: data comes in as CSV, and there are no transactions, subqueries, window functions or outer joins. It trusts the server and the data owner, and it doesn't defend against timing attacks. One test, `QueryServiceTest.AvgAndSumWithBounds`, fails in 1–2% of runs because it checks real random noise against a fixed tolerance.

## Building and testing

The engine needs GCC 16. I build it on Arch with system packages; `.github/workflows/ci.yml` shows the full setup.

```bash
cmake -S engine -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DLDB_SANITIZE=address
cmake --build build
ASAN_OPTIONS=detect_container_overflow=0 ctest --test-dir build --output-on-failure

cd control-plane && npm ci && npx prisma generate && npm run lint && npm test
cd ../console && npm ci && npm run lint && npm test && npm run build
```

The control plane also has end-to-end tests that need PostgreSQL, see [its README](control-plane/README.md). The console has [its own](console/README.md) too.

For the details there is the [spec](docs/SPEC.md) (in Russian) and the original [project description](docs/LaplaceDB_opis_projektu.pdf) (in Polish).

MIT license.
