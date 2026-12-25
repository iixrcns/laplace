# LaplaceDB (ε-DB) — техническая спецификация

Источник требований: `docs/LaplaceDB_opis_projektu.pdf` (опис проекта, 26.10.2026).
Этот документ уточняет его до уровня реализации. Если они расходятся, верен этот документ;
изменения требований фиксируются здесь же (раздел 14).

Обозначения: **[MUST]** — обязательно к 15.12.2026, **[SHOULD]** — желательно,
**[CUT]** — кандидат на вырезание при нехватке времени.

---

## 1. Цель и границы

Движок SQL-базы только для чтения, который отвечает на агрегирующие запросы с гарантией
(ε, δ)-дифференциальной приватности на уровне «единицы приватности» (например, пациента).

**Модель угроз.** Аналитик — противник: шлёт произвольные адаптивные запросы.
Инфраструктура и владелец данных доверенные. Не защищаемся от: скомпрометированного сервера,
атак по времени (timing side channels), атак на плавающую точку вне движка.

**Вне рамок:** транзакции и изменение данных (загрузка только пакетная), подзапросы, оконные функции,
внешние JOIN, стоимостной оптимизатор, репликация.

---

## 2. Репозиторий

```
laplacedb/
  docs/SPEC.md              этот файл
  engine/                   C++26, CMake
    CMakeLists.txt
    vcpkg.json
    src/
      common/               Result, ошибки, ID, логирование, crc32c, rational
      storage/              формат .lseg, SegmentWriter/Reader, manifest, CSV-импорт
      catalog/              catalog.json, метаданные приватности
      sql/                  лексер, парсер, AST, binder
      plan/                 логический план, оптимизатор, физический план
      privacy/              анализатор, rewriter, шум, выбор групп, BudgetLedger (WAL)
      exec/                 векторный исполнитель, операторы, morsel-параллелизм
      net/                  сервер протокола PostgreSQL v3 (Asio, корутины)
      dist/                 gRPC: EngineAdmin, Worker; координатор
      server/               main(), конфиг, сборка сервисов
    proto/                  engine_admin.proto, worker.proto
    tests/                  GoogleTest, по каталогу на модуль
    bench/                  Google Benchmark
  control-plane/            NestJS 12 + Prisma
  console/                  React + Vite
  deploy/
    docker/                 Dockerfile'ы, docker-compose.yml (локальный кластер)
    terraform/              Azure: AKS, PostgreSQL Flexible, Blob, ACR
    k8s/                    манифесты / Helm
    monitoring/             prometheus.yml, дашборды Grafana, алерты, otel-collector
  .github/workflows/        CI: сборка движка (gcc16, ASan/UBSan, TSan), тесты, lint, образы
```

---

## 3. Общие соглашения движка

- C++26, GCC 16, `-Wall -Wextra -Werror` в CI, без исключений в горячем пути: ошибки через
  `Result<T>` (`std::expected<T, Error>`).
- `Error { Code code; std::string message; std::string hint; }`; `Code` отображается в SQLSTATE.
- Идентификаторы: `DatasetId = uint64`, `TableId = uint64`, `QueryId = 16 байт (UUIDv7)`.
- Бюджеты везде целые: **ε в микро-единицах (×10⁶), δ в пико-единицах (×10¹²)**,
  `uint64`. Никакой плавающей точки в учёте бюджета и в генерации шума.
- Время — `std::chrono::system_clock`, в логах UTC ISO-8601.
- Логи — структурированный JSON в stderr (`{"ts","level","msg",...}`) + OTel trace_id.
- Отмена — `std::stop_token`, проверяется между morsel'ами и между пакетами.

### 3.1 Коды ошибок

| Code | SQLSTATE | Когда |
|---|---|---|
| `LDB01` PrivacyViolation | `LDB01` | Запрос нарушает правила приватности (раздел 7.2). Сообщение + подсказка. |
| `LDB02` BudgetExhausted | `LDB02` | Не хватает оставшегося ε или δ набора. |
| `LDB03` ApprovalRequired | `LDB03` | Стоимость > порога автоодобрения; создан запрос на одобрение, его id в `hint`. |
| `LDB04` EpsilonTooLarge | `LDB04` | Запрошенное ε > `max_epsilon_per_query`. |
| `LDB05` ApprovalInvalid | `LDB05` | id одобрения не найден / не тот SQL / использован / истёк. |
| SyntaxError | `42601` | Ошибка разбора. |
| UndefinedTable / Column | `42P01` / `42703` | Binder. |
| TypeMismatch | `42804` | Binder. |
| AuthFailed | `28P01` | Неверный токен. |
| AccessDenied | `42501` | Нет гранта на набор. |
| QueryCanceled | `57014` | Отмена. |
| Internal | `XX000` | Прочее. |

---

## 4. Хранилище (storage, catalog) [MUST]

### 4.1 Каталог данных узла
```
data/
  catalog.json                     наборы, таблицы, схемы, метаданные приватности, политика (снимок)
  ledger.wal                       журнал бюджета (только координатор)
  datasets/<ds_id>/<table>/shard-<n>/
    manifest.json                  {"version":N,"segments":[{"file","rows","min/max по колонкам"}]}
    seg-000001.lseg
```
Атомарная запись любого файла: `tmp` → `fsync(file)` → `rename` → `fsync(dir)`.

### 4.2 Типы
`BOOL, INT64, FLOAT64, STRING, DATE` (DATE = int32 дней от 1970-01-01). Все колонки nullable,
NULL-битмап на колонку.

### 4.3 Формат сегмента `.lseg` (до 65 536 строк)
```
"LAPLSEG1" | u32 version=1 | column chunks (каждый выровнен на 64 B)
| footer | u32 footer_len | u32 crc32c(footer) | "LAPLSEG1"
footer:   u32 row_count, u16 column_count, затем на колонку:
          str name (u32 len + bytes), u8 type, u8 encoding, u8 compression,
          u64 offset, u64 size (хранимый), u64 raw_size (до сжатия), u32 crc32c(stored chunk),
          u32 null_count, u8 has_minmax, min, max (i64 / f64 / str ≤ 64 B)
chunk:    u8 has_nulls [bitmap ⌈n/8⌉, бит=1 → не NULL] [закодированные значения]
          PLAIN int: n×i64 | BITPACK: i64 base, u8 width, packed | RLE: u32 runs, (i64, u32)×runs
          PLAIN f64: n×f64 | PLAIN str: u32 offsets[n+1], bytes | DICT: u32 k, PLAIN-словарь, u8 width, packed коды
```
Кодировки: `PLAIN=0`, `BITPACK=1` (INT64/DATE/BOOL: frame-of-reference min + битовая ширина),
`DICT=2` (STRING: словарь + bitpacked коды), `RLE=3` (пары value,run). Выбор — наименьший размер.
Сжатие: `NONE=0`, `LZ4=1`, `ZSTD=2` поверх кодировки, если выигрыш > 10%.
Чтение: проверка magic, CRC футера, CRC чанка при первом чтении.
Пропуск сегментов по min/max для предикатов вида `col op const`.

### 4.4 Импорт CSV [MUST]
1. Детект схемы по первым 1000 строкам: INT64 → FLOAT64 → DATE (`YYYY-MM-DD`) → BOOL → STRING.
   Пустое поле = NULL. RFC 4180 (кавычки, экранирование `""`), разделитель `,`, заголовок обязателен.
2. Импорт: потоковое чтение → строки маршрутизируются в шард `xxhash64(privacy_unit) % shard_count`.
   **Все строки одной единицы приватности — в одном шарде** (это нужно для локального
   ограничения вклада, раздел 7.3).
3. Значения FLOAT64 в колонках с границами хранятся как есть; квантование — при агрегации.
4. Строка без значения privacy_unit отклоняется (счётчик отклонённых строк в отчёте об импорте).
5. Источник: локальный путь (dev) или URL Azure Blob с SAS (prod). Прогресс: байты/строки.

---

## 5. SQL [MUST]

### 5.1 Поддерживаемая грамматика
```
statement   := select | explain_privacy | set | show | begin_noop
explain_privacy := EXPLAIN PRIVACY select
set         := SET name (= | TO) literal          -- laplace.epsilon, laplace.approval, ...
select      := SELECT [DISTINCT]? select_list FROM table_ref (join)*
               [WHERE expr] [GROUP BY expr_list] [HAVING expr]
               [ORDER BY order_list] [LIMIT int]
join        := [INNER] JOIN table_ref ON expr
select_list := item (, item)*     item := expr [[AS] ident] | *
expr        := Pratt: OR < AND < NOT < сравнения (=,<>,!=,<,<=,>,>=, IS [NOT] NULL,
               [NOT] IN (...), [NOT] BETWEEN, [NOT] LIKE) < +,- < *,/,% < унарный -
               < первичные: литерал, колонка, t.колонка, (expr), функция, CASE WHEN ... END,
               CAST(expr AS type), expr::type
aggregates  := COUNT(*) | COUNT(expr) | COUNT(DISTINCT expr) | SUM(expr) | AVG(expr)
```
Ключевые слова регистронезависимы, идентификаторы приводятся к нижнему регистру, `"..."` —
идентификатор с сохранением регистра, `'...'` — строка. Комментарии `--` и `/* */`.
Для совместимости с клиентами (psql, psycopg, DBeaver) отвечаем на служебные запросы:
`SELECT version()`, `SHOW ...`, `SET ...`, `BEGIN/COMMIT/ROLLBACK` (no-op),
минимальные `pg_catalog`/`information_schema` запросы метаданных — **без** доступа к данным
(только схема). [SHOULD] для BI-инструментов.

### 5.2 Binder
Разрешает имена (таблица/алиас/колонка), типы, проверяет агрегаты/GROUP BY по правилам SQL,
помечает выражения, ссылающиеся на privacy_unit, и колонки с границами / публичным доменом.

---

## 6. План и исполнение

### 6.1 Логический план
`Scan → Filter → Join → (BoundContributions) → Aggregate → (PartitionSelect) → (NoisyAggregate)
→ Having → Project → Sort → Limit`.
Оптимизатор правилами: проталкивание предикатов в Scan (с использованием min/max сегментов),
отсечение колонок, свёртка констант.

### 6.2 Исполнитель [MUST]
- `DataChunk` = вектор колонок по ≤ 2048 значений (`Vector`: тип, данные, null-битмап, selection).
- Операторы: `TableScan`, `Filter`, `Project`, `HashJoin` (inner, equi), `HashAggregate`,
  `BoundContributions`, `PartitionSelect`, `NoisyAggregate`, `Sort`, `Limit`.
- Параллелизм morsel-driven: morsel = сегмент; пул потоков = `hardware_concurrency`;
  thread-local хеш-таблицы агрегации, затем слияние.
- Агрегация двухфазная: локальная частичная (worker/потоки) → финальное слияние на координаторе.

---

## 7. Приватность (privacy) [MUST] — ядро проекта

### 7.1 Параметры запроса
- ε запроса: `SET laplace.epsilon = 0.5` (по умолчанию `policy.default_epsilon`, = max/4).
  Округляется вниз до микро-ε. Должно быть `0 < ε ≤ max_epsilon_per_query` иначе `LDB04`.
- δ запроса: используется только для выбора групп (7.5); `SET laplace.delta`, по умолчанию
  `1e-7`; не больше оставшегося δ.
- Лимиты вклада: `SET laplace.max_groups = k`, `SET laplace.max_rows = m`, по умолчанию из политики.
- Одобрение: `SET laplace.approval = '<uuid>'` (одноразово, привязано к `sha256(нормализованный SQL)`
  и параметрам).

### 7.2 Правила отклонения (`LDB01`, всегда с подсказкой)
1. В SELECT-списке верхнего уровня все выходные выражения должны быть агрегатами или ключами
   GROUP BY (или выражениями над ними). `SELECT *`, `SELECT col` без агрегата → отказ.
   Подсказка: «используйте COUNT/SUM/AVG с GROUP BY».
2. GROUP BY по privacy_unit или по выражению от него → отказ.
3. `SUM/AVG(col)` требует границ `[L, U]` колонки (или выражения `CAST`/арифметики над одной
   колонкой — не поддерживается: только «голая» колонка) → иначе отказ с подсказкой
   «владелец должен задать границы колонки».
4. `MIN/MAX/STDDEV/…` — не поддерживаются → отказ.
5. JOIN допускается только по равенству privacy_unit обеих таблиц (`a.pid = b.pid`)
   или с таблицей без privacy_unit, помеченной владельцем как публичная [CUT]. Иначе отказ.
6. `COUNT(DISTINCT x)`: x — privacy_unit или любая колонка (см. чувствительность ниже).
7. Запросы к служебным/метаданным таблицам не тратят бюджет и не видят данных.
8. Агрегаты внутри WHERE/JOIN ON запрещены (грамматика и так не допускает подзапросов).
HAVING, ORDER BY, LIMIT, выражения над агрегатами — **постобработка** зашумлённых значений,
разрешены и бесплатны.

### 7.3 Ограничение вклада (`BoundContributions`)
Выполняется на шарде (все строки единицы приватности в одном шарде, 4.4):
1. Для каждой единицы u: если она попадает более чем в k групп — оставляем k групп,
   выбранных равномерно случайно (ключ сортировки = `SecureRng`).
2. В каждой оставшейся группе у u — не более m строк (случайная выборка резервуаром).
3. Значения SUM/AVG обрезаются к `[L, U]` и квантуются: `q = round(v / g)`, `g` = гранулярность
   набора (FLOAT64) или 1 (INT64). Далее всё в целых `int64` (с проверкой переполнения, `__int128`
   для сумм).
Для `COUNT(DISTINCT pu)` строка единицы в группе считается один раз (m фактически = 1).

### 7.4 Чувствительности (L1) и шум
Пусть `A` — число агрегатов в запросе, ε_agg = ε_query − ε_sel (7.5) делится поровну:
`ε_i = ε_agg / A` (в микро-ε, деление с округлением вниз; остаток не тратится).

| Агрегат | Δ (в квантах) | Комментарий |
|---|---|---|
| `COUNT(*)`, `COUNT(col)` | `k·m` | |
| `COUNT(DISTINCT pu)` | `k` | |
| `COUNT(DISTINCT col)` | `k·m` | единица вносит ≤ m разных значений в группу |
| `SUM(col)` | `k·m·max(|L|,|U|)/g` | в квантах |
| `AVG(col)` | как SUM + COUNT | `ε_i` делится пополам; AVG = noisy_sum / max(1, noisy_count), затем обрезка к [L,U] |

Шум: **дискретный Лаплас** `DLap(t)` с `t = Δ / ε_i` — рациональное число
`t = Δ·10⁶ / ε_i_micro` (числитель/знаменатель `uint64`, сокращены по НОД).
Это даёт ε_i-DP для каждого агрегата; по последовательной композиции — ε_agg на все агрегаты.

**Точный сэмплер** (Canonne, Kamath, Steinke 2020, «The Discrete Gaussian for DP», алгоритм 2):
1. `Bernoulli(p = n/d)`: `uniform(d) < n`.
2. `Bernoulli(exp(-γ))`, γ = n/d рационально: для γ ∈ [0,1] — цепочка `K` с `Bernoulli(γ/k)`;
   для γ > 1 — `⌊γ⌋` раз `Bernoulli(exp(-1))` и затем `Bernoulli(exp(-(γ-⌊γ⌋)))`.
3. `DLap(t = s/t_den)`: U ← uniform(s); D ← Bernoulli(exp(-U/s)); если ¬D — повтор;
   V ← 0; пока Bernoulli(exp(-1)) → V++; X = U + s·V; Y = ⌊X / t_den⌋; B ← bit;
   если B=1 и Y=0 — повтор; вернуть (1−2B)·Y.
   (Параметры согласно статье: шкала t = s/t_den; при реализации проверяем по эталонному коду
   статьи и статистическими тестами: среднее, дисперсия `2e^{-1/t}/(1-e^{-1/t})²`, χ² по PMF.)
`SecureRng`: libsodium `randombytes_uniform` / `randombytes_buf`; интерфейс `uniform(n)`, `bit()`.
В тестах — детерминированный `TestRng` за тем же интерфейсом (**только** в тестовой сборке).

**Доверительный интервал** (выдаётся в EXPLAIN PRIVACY и в консоли): для DLap с параметром t
`P(|X| ≥ x) = 2·e^{-x/t}/(1+e^{-1/t})` → 95%-полуширина `x = ⌈t·ln(2/(0.05·(1+e^{-1/t})))⌉`.
Это «отображаемая» величина — здесь double допустим (не влияет на приватность).

### 7.5 Выбор групп (`PartitionSelect`)
- Если все ключи GROUP BY имеют **публичный домен** (`column_meta.public_domain`) — выдаём
  декартово произведение доменов (включая пустые группы с шумом), фильтр WHERE по ключам
  применяется к домену. ε_sel = 0, δ не тратится. Строки с ключом вне домена отбрасываются.
- Иначе — **порог с шумом Лапласа** (Wilson et al. 2020, «Differentially Private SQL with Bounded
  User Contribution»): для каждой группы считается `n_u` = число разных единиц (после
  ограничения k), добавляется `DLap(k/ε_sel)`, группа выдаётся, если результат ≥ τ, где
  `τ = 1 + (k/ε_sel)·ln(k/(2δ))` (округление вверх). Стоимость: (ε_sel, δ).
  ε_sel = ε_query/2 по умолчанию (настраивается `laplace.selection_share`).
- Без GROUP BY — одна группа, всегда выдаётся, ε_sel = 0.

### 7.6 Стоимость и учёт бюджета
`cost = (ε_query, δ_query_used)` — ровно то, что вошло в механизмы.
Порядок (рис. 6 описания):
1. Анализ и rewrite → `PrivacyPlan{plan, cost, mechanisms[]}`.
2. `cost.ε > max_epsilon_per_query` → `LDB04`.
3. `cost.ε > auto_approve_epsilon` и нет валидного одобрения → `LDB03`, событие `APPROVAL_REQUESTED`.
4. `BudgetLedger::reserve(ds, cost)` → если `spent + reserved + cost > total` → `LDB02`.
5. Выполнение (локально или на воркерах) → слияние → выбор групп → шум (**только на координаторе,
   один раз**).
6. `commit(reservation, query_id)`: запись WAL + `fdatasync` → **только после этого** ответ клиенту.
7. Ошибка/отмена после шага 4 и до 6 → `release` (бюджет не списан, результат не выдан).
   Ошибка после начала отправки невозможна: результат материализуется целиком до commit.

### 7.7 BudgetLedger (WAL)
Запись: `u32 len | u32 crc32c(payload) | payload{ u8 type | u64 dataset | 16B query_id | u64 eps_micro |
u64 delta_pico }`. Типы: `1=COMMIT`, `2=SET_TOTAL` (изменение общего бюджета, query_id = 0).
- Резервации только в памяти (при падении резерв исчезает — результат не был выдан, корректно).
- Восстановление: чтение записей до первой битой (короткая/плохой CRC) → усечение хвоста.
- Конкурентность: один мьютекс на ledger; `commit` группирует fsync (group commit) [SHOULD].
- `spent(ds)`, `remaining(ds)` — для консоли и метрик.
- Тест на отказоустойчивость: убийство процесса (`fork` + `SIGKILL`) в случайный момент
  N раз → после рестарта `acked ≤ spent ≤ acked + 1 запрос` (последний commit мог стать
  durable, но ответ не успел уйти — переучёт безопасен для DP, недоучёт недопустим).
  Реализовано: `tests/privacy/budget_ledger_test.cpp`, `SurvivesSigkill`.

### 7.8 EXPLAIN PRIVACY
Возвращает таблицу: `mechanism | aggregate | sensitivity | epsilon | delta | noise_scale | ci95`
плюс итог `total_epsilon, total_delta, remaining_epsilon, requires_approval`. Бюджет не тратится,
данные не читаются (кроме схемы).

---

## 8. Сеть: протокол PostgreSQL v3 (net) [MUST]

- Asio, `co_spawn`, одна корутина на соединение, исполнение запроса — в пуле потоков
  исполнителя (`co_await` на завершение).
- Startup: `SSLRequest` → `N` (TLS [CUT]), `StartupMessage{user, database}` →
  `AuthenticationCleartextPassword` → пароль = API-токен; проверка `sha256(token)` по снимку
  токенов от control plane; `database` = имя набора; проверка гранта.
  Затем `ParameterStatus` (server_version=16.0, client_encoding=UTF8, DateStyle=ISO, integer_datetimes=on,
  standard_conforming_strings=on), `BackendKeyData`, `ReadyForQuery`.
- Simple query (`Q`) [MUST]; extended query (`P/B/D/E/S`) без параметров-типов, текстовый формат
  [MUST — нужен psycopg/JDBC].
- `RowDescription` с OID типов: bool 16, int8 20, float8 701, text 25, date 1082.
- Ошибки: `ErrorResponse` с полями S, V, C (SQLSTATE), M, H (hint).
- `CancelRequest` по (pid, secret) → `stop_source.request_stop()`.
- Только чтение: любые DDL/DML → `0A000`/`25006`.

---

## 9. Распределённый режим (dist) [MUST, упрощённо]

Один бинарник `laplaced`, роль из конфига: `coordinator` или `worker`.
- Шарды статически назначены воркерам: `shard i → worker i % W` (конфиг/каталог).
- Координатор хранит каталог и ledger; воркеры — данные своих шардов и копию каталога.
- `worker.proto`:
  - `ExecuteFragment(FragmentRequest) → stream PartialBatch` — сериализованный фрагмент плана
    (Scan/Filter/Join/BoundContributions/частичная агрегация) + параметры приватности (k, m, границы,
    гранулярность). Ответ — колоночные частичные агрегаты (ключи групп, суммы в квантах,
    счётчики, множества единиц для выбора групп — либо уже посчитанные `n_u` по группам).
  - `ImportRows(stream RowBatch)` — строки для своих шардов.
  - `Health()`.
- Шум и выбор групп — только на координаторе после слияния.
- Отказ воркера → запрос падает с ошибкой, бюджет освобождается (release). Без повторов [CUT].
- Режим `coordinator` с `W = 0` исполняет всё локально (dev, тесты).

**Важно для корректности DP**: ограничение «≤ k групп на единицу» требует видеть все строки
единицы — гарантируется шардированием по privacy_unit; JOIN только по privacy_unit — тоже
локален в шарде.

---

## 10. EngineAdmin gRPC (NestJS ↔ координатор) [MUST]

```
service EngineAdmin {
  rpc CreateDataset(CreateDatasetReq) returns (CreateDatasetResp);      // name, privacy_unit, eps/delta total, shards
  rpc InferSchema(InferSchemaReq) returns (InferSchemaResp);            // source uri → колонки/типы
  rpc StartImport(StartImportReq) returns (ImportJob);                   // таблица, схема, границы, домены
  rpc GetImportStatus(ImportJobId) returns (ImportJob);
  rpc PushAuth(AuthSnapshot) returns (Ack);        // полная замена: token_hash → user_id, expires; grants
  rpc PushPolicy(PolicySnapshot) returns (Ack);    // dataset → max_eps, auto_eps, k, m, default_eps, version
  rpc GrantApproval(Approval) returns (Ack);       // id, dataset, user, sql_hash, eps, delta, expires
  rpc ExecuteQuery(QueryReq) returns (QueryResp);  // из консоли: user, dataset, sql, settings
  rpc ExplainPrivacy(QueryReq) returns (PrivacyPlanResp);
  rpc GetBudget(DatasetId) returns (Budget);
  rpc ClusterStatus(Empty) returns (ClusterStatusResp);  // узлы, шарды, состояние
  rpc StreamEvents(EventsReq) returns (stream EngineEvent); // QUERY_EXECUTED/REJECTED, APPROVAL_REQUESTED,
                                                            // APPROVAL_USED, IMPORT_PROGRESS; с курсором (seq)
}
```
Аутентификация gRPC: общий секрет в метаданных (`x-engine-key`) + mTLS в prod [CUT до секрета].
События нумеруются `seq`; движок держит кольцевой буфер + файл событий, NestJS переподключается
с последнего `seq` (at-least-once, идемпотентность по `query_id`).

---

## 11. Control plane (NestJS 12, Prisma, PostgreSQL) [MUST]

Схема БД — ровно раздел 8 описания (user, organization, membership, dataset, dataset_table,
column_meta, policy, dataset_grant, api_token, refresh_token, query_log, approval_request, audit_event)
+ `policy.default_epsilon_micro`, `approval_request.expires_at`, `approval_request.delta_cost_pico`.

Модули: `auth` (argon2id, JWT access 15 мин + refresh 7 дней с ротацией, httpOnly cookie для refresh),
`users/orgs`, `datasets` (+ SAS upload URL, локально — прямой upload в `/uploads`), `tables/columns`,
`policies`, `grants`, `tokens`, `queries` (run/explain/history), `approvals`, `audit`,
`notifications` (WebSocket gateway, socket.io), `cluster`, `engine` (gRPC клиент + синхронизация).

**Синхронизация.** Любое изменение токенов/грантов/членства → `PushAuth` полным снимком;
изменение политики → `PushPolicy`. При старте NestJS и при переподключении движка — полный push.
Движок без снимка отклоняет все PG-подключения.

**Аудит.** `audit_event.hash = SHA-256(prev_hash ‖ canonical_json(payload ‖ ts ‖ action ‖ actor ‖ dataset))`.
Вставка последовательная (advisory lock), роль приложения: только INSERT/SELECT
(миграция: `REVOKE UPDATE, DELETE`). `GET /audit/verify` проходит цепочку и сообщает первый разрыв.
Экспорт CSV с фильтрами (время, актор, действие, набор).

**REST API** (префикс `/api`, JWT, `RolesGuard` по membership в организации набора):
```
POST /auth/login | /auth/refresh | /auth/logout   GET /auth/me
GET/POST /orgs  POST /orgs/:id/members  DELETE /orgs/:id/members/:uid   (admin)
GET/POST /users  PATCH /users/:id/block                                   (admin)
GET/POST /datasets  GET /datasets/:id  GET /datasets/:id/budget
POST /datasets/:id/upload-url  POST /datasets/:id/tables (infer)  PUT /tables/:id/schema  POST /tables/:id/import
GET/PUT /datasets/:id/policy
GET/POST/DELETE /datasets/:id/grants
GET/POST/DELETE /tokens
POST /datasets/:id/query  POST /datasets/:id/explain  GET /queries?dataset=&mine=
GET /approvals?status=  POST /approvals/:id/approve|reject
GET /audit  GET /audit/export.csv  GET /audit/verify
GET /cluster
WS /ws  события: approval.requested, approval.decided, import.progress, query.executed
```

## 12. Консоль (React, Vite, TanStack Query, Monaco) [MUST]

Экраны по ролям: логин; выбор организации; **Владелец**: наборы, мастер создания набора, загрузка CSV
и редактор схемы (типы, границы, публичные домены, privacy unit), политика, гранты, график расхода
бюджета. **Аналитик**: список доступных наборов + схема, SQL-консоль (Monaco, подсветка, Ctrl+Enter,
кнопка «Оценить стоимость», результат с ±CI95, оставшийся бюджет), история, токены API, статус
заявок. **Инспектор**: очередь заявок (SQL, стоимость, остаток), решение с комментарием, аудит с
фильтрами, экспорт, проверка целостности. **Админ**: организации, пользователи/роли, состояние
кластера, ссылки на Grafana. Уведомления — тосты из WebSocket.

## 13. Инфраструктура, CI/CD, мониторинг

- **Локально [MUST]:** `docker compose up` — postgres, control-plane, console (nginx), coordinator,
  2 worker, azurite (Blob эмулятор) [SHOULD], otel-collector, prometheus, grafana.
- **CI (GitHub Actions) [MUST]:** engine: gcc-16 контейнер, сборка Debug+ASan/UBSan, тесты, TSan-джоб
  для exec/ledger/net; control-plane: lint, unit, e2e на postgres-сервисе; console: lint, build;
  сборка и push образов в ACR по тегу.
- **Azure [SHOULD]:** Terraform — RG, ACR, AKS (1 пул, 3 узла), PostgreSQL Flexible Server,
  Storage Account + контейнер `uploads`, Key Vault для секретов; k8s: Deployment control-plane,
  console; StatefulSet coordinator (PVC для data/ и ledger.wal) и workers (PVC).
- **Мониторинг [MUST базово]:** движок отдаёт `/metrics` (Prometheus text, свой мини-HTTP на Asio):
  `ldb_queries_total{status}`, `ldb_query_duration_seconds` (histogram), `ldb_budget_remaining_epsilon{dataset}`,
  `ldb_rows_scanned_total`, `ldb_worker_up{node}`, `ldb_wal_fsync_seconds`. NestJS — prom-client.
  Трейсинг OTel: NestJS (авто-инструментация) → gRPC metadata `traceparent` → движок
  (OTel C++ SDK [CUT] → иначе только проброс trace_id в логи). Алерты: worker down, budget < 10%,
  p95 latency > 2 c. Дашборд Grafana: запросы, латентность, бюджеты, узлы.

## 14. План работ (с 08.12.2026) и журнал изменений

| День | Цель |
|---|---|
| 08.12 | Спецификация, каркас репо, common, privacy-ядро (rational, DLap, ledger) с тестами |
| 09.12 | storage (.lseg, manifest, CSV-импорт), catalog; SQL лексер/парсер/binder |
| 10.12 | План, исполнитель (scan/filter/agg/join), privacy analyzer + rewriter, EXPLAIN PRIVACY |
| 11.12 | PG-протокол (psql end-to-end); control-plane: Prisma, auth, datasets, tokens, grants (параллельно) |
| 12.12 | EngineAdmin gRPC, синхронизация, approvals, audit; консоль: основные экраны (параллельно) |
| 13.12 | dist: worker'ы, фрагменты, слияние; docker-compose; мониторинг |
| 14.12 | CI, Terraform/AKS, e2e-сценарии всех UC, нагрузочный тест, фиксы |
| 15.12 | Сдача: рабочая система. Далее до 12.01 — отчёт и презентация |

**Статус на 08.12 (вечер):** готово всё из плана до 13.12 включительно, кроме инфраструктуры:
storage, SQL, binder, исполнитель, приватность (анализатор, ограничение вклада, шум, выбор групп, ledger),
PG-протокол, EngineAdmin gRPC, `laplaced` (coordinator/worker), распределённый режим, control plane
с реальным gRPC-клиентом, консоль. Сквозная проверка psql + control plane + движок пройдена
(импорт, GROUP BY с шумом, LDB01, бюджет, аудит, LDB03 → одобрение → одноразовое использование).
Осталось: Docker/compose, CI, Terraform/AKS, Grafana (в работе), OTel-трейсинг [CUT], ручная
проверка консоли в браузере, нагрузочный тест, отчёт и презентация (до 12.01).

Журнал изменений требований относительно описания:
- 2026-12-08: способ задания ε запроса — `SET laplace.epsilon` (в описании не уточнён);
  добавлены коды `LDB04`, `LDB05`; уточнены формулы чувствительности и выбора групп;
  `policy.default_epsilon_micro`, `approval_request.expires_at`, `delta_cost_pico`.
- 2026-12-08: **хеш одобрения считает только движок**: `sql_hash = SHA-256(to_sql(канонический AST) ‖
  ε ‖ δ ‖ k ‖ m)`. При `LDB03` движок кладёт в ошибку `approval_id` и `sql_hash`; строку
  `approval_request` создаёт control plane из этого ответа (HTTP 202) и при `PG`-запросах — из события
  `APPROVAL_REQUESTED` (идемпотентно по `approval_id`). Control plane хеш сам не вычисляет.
- 2026-12-08: control plane добавил `created_at` в query_log, approval_request, api_token, refresh_token;
  LDB-ошибки → HTTP 422, синтаксис → 400, LDB03 → 202. Глобальный admin не обходит роли набора.
- 2026-12-08: gRPC-контракты зафиксированы в `engine/proto/engine_admin.proto` и `engine/proto/worker.proto`.
  Ошибки вычисления над строками (деление на 0, переполнение, неудачный CAST) дают NULL, а не ошибку —
  иначе сам факт ошибки раскрывает наличие строки. Остаток деления ε между механизмами не списывается.
- 2026-12-08: control plane: таблица `engine_cursor` (позиция в потоке событий), `dataset_table.source_uri`,
  `policy.default_delta_pico` (по умолчанию 1e-7), эндпоинты `GET /orgs/:id/members`,
  `GET /datasets/:id/budget/history`, `GET /config` (адрес PG движка). `publicDomain` — массив скаляров по типу колонки.
- 2026-12-08: dist — воркер получает параметры ограничения вклада (k, m, границы в квантах, публичный домен)
  от координатора, а не из своей копии каталога: устаревший каталог воркера не может занизить
  чувствительность, под которую откалиброван шум.
- 2026-12-09: журнал событий движка (`StreamEvents`) стал постоянным: `data/events.jsonl`, событие
  пишется и `fdatasync` до того, как его увидит поток; после рестарта `seq` продолжается. Раньше журнал
  жил в памяти, и после рестарта координатора события (в т.ч. `APPROVAL_REQUESTED` из psql и записи
  для аудита) терялись. Если курсор читателя впереди журнала (каталог данных заменён), движок отдаёт
  журнал с начала, control plane сбрасывает курсор (обработчики идемпотентны).
- 2026-12-09: gRPC-серверы движка принимают keepalive-пинги клиентов раз в 10 с (по умолчанию gRPC
  рвал соединение `ENHANCE_YOUR_CALM`).
- 2026-12-09: Azure for Students: разрешены 5 регионов, нет PostgreSQL Flexible Server и большинства
  размеров ВМ, квота 6 vCPU. Terraform: `managed_postgres = false` → PostgreSQL в кластере
  (`deploy/k8s/postgres.yaml`).
- 2026-12-10: **развёртывание в Azure — одна ВМ с docker compose вместо AKS.** У Azure for Students квота
  0 vCPU на все семейства, которые AKS принимает в разрешённых регионах (только v7), а запрос на увеличение
  отклоняется (`ResourceNotAvailableForOffer`). Terraform: `aks_enabled = false`, `vm_enabled = true`
  (`deploy/terraform/vm.tf`, Ubuntu 24.04, `Standard_B4s_v2`, `vm_location = austriaeast` — во francecentral
  нет свободной ёмкости). Ресурсная группа, ACR, Key Vault, Storage остаются во francecentral. Наружу открыты
  консоль (18080, API через её `/api`), PG-порт движка (15433), Grafana (13001); SSH — только с адреса автора.
  Манифесты k8s сохранены; compose получил `PUBLIC_HOST` (адрес в консоли, CORS, ссылка на Grafana).
- 2026-12-10: демо-набор (`console/scripts/seed-demo.mjs`) создаётся с 2 шардами (`DEMO_SHARDS`), иначе
  при 2 воркерах все данные лежали на одном. Приёмка (§15) проверена скриптом `deploy/scripts/acceptance.py`:
  п. 2–4 на локальном стеке (13/13), п. 2 (`kill -9`), 5, 6 (Grafana/Prometheus) — на Azure; п. 5 и 7 — также
  юнит-тестами (`ClusterTest.DistributedPartialsEqualLocal`, `DiscreteLaplace.*`, 191/191).
- 2026-12-10: нагрузочный тест (`deploy/scripts/loadtest.mjs`) нашёл задержку ~50 мс на каждый запрос:
  наблюдатель отмены gRPC-вызова спал по 50 мс, и конец вызова ждал его. Заменён на `CancelWatcher`
  (ожидание на stop-aware condition variable). Локально, 100 тыс. строк: p50 при 1 клиенте 55 → 13 мс,
  пропускная способность 73 → ~246 запросов/с. Azure (1 ВМ B4s_v2, 4 vCPU; 1 млн строк, 4 шарда; клиенты
  по сети): 1 клиент — 9 запр/с, p95 0.24 с; 8 клиентов — 16 запр/с, p95 0.69 с; 32 клиента — 16 запр/с,
  p95 2.15 с. Предел — CPU воркеров (≈16 млн строк/с на 4 vCPU); цель p95 < 2 с выполняется до ~30
  одновременных клиентов. B-серия — burstable: при исчерпании CPU-кредитов цифры будут ниже.
- 2026-12-10: **поправка к нагрузочному тесту.** Генератор данных (LCG на float) терял точность: в наборе
  `loadtest` было ~5 тыс. пациентов вместо 100 тыс., поэтому ограничение вклада работало дёшево. Перепрогон
  на наборе `loadtest2` (1 млн строк, 99 992 пациента, 4 шарда; Azure B4s_v2, клиенты по сети):
  1 клиент — 4.3 запр/с, p50 0.18 с, p95 0.44 с; 8 — 4.4 запр/с, p95 2.5 с; 16 — 4.3 запр/с, p95 4.4 с;
  32 — 4.3 запр/с, p95 8.1 с. Один клиент уже загружает все 4 vCPU (≈4.4 млн строк/с). Цель p95 < 2 с
  выполняется примерно до 6 одновременных клиентов. Узкое место — ограничение вклада в `exec/shard_exec.cpp`
  (строковые ключи единицы и группы на каждую строку, вложенные `unordered_map`, сортировка единиц как строк);
  на старом наборе с 5 тыс. пациентов та же ВМ даёт 16 запр/с.
- 2026-12-10: ограничение вклада ускорено (плотные id единиц и групп вместо вложенных `unordered_map` со
  строковыми ключами, ключи кодируются прямо из колонок). Порядок обхода и случайные выборы не изменились:
  тесты `ContributionBounding.*` фиксируют результаты при `TestRng` (INT64- и STRING-единицы), точные
  min(строк, m), k = 1 и χ² равномерности выбора групп и строк. Release, шард 250 тыс. строк / 25 тыс.
  единиц: 219 → 62 мс (GROUP BY COUNT), 241 → 66 мс (GROUP BY AVG). Azure, `loadtest2`: 1 клиент —
  7.4 запр/с, p95 0.16 с; 8 — 9.8 запр/с, p95 1.0 с; 16 — 9.8 запр/с, p95 1.8 с; 32 — 9.9 запр/с, p95 3.4 с.
  Цель p95 < 2 с выполняется примерно до 16 одновременных клиентов.
- 2026-12-10: известная нестабильность: `QueryServiceTest.AvgAndSumWithBounds` падает в ~1–2 % прогонов
  (настоящий шум SUM против допуска 5 %), так было и до оптимизации. Тест не ослаблен.
- 2026-12-14: сервисы compose получили `restart: unless-stopped`. После остановки ВМ в Azure (deallocate) стек
  сам не поднимался (`restart=no`). Проверено перезагрузкой ВМ. Повторная приёмка на Azure (п. 2–3): 8/8.

## 15. Критерии приёмки (15.12)

1. psql: `psql "host=... dbname=hospital user=a password=<token>"` →
   `SELECT dept, COUNT(*), AVG(stay_days) FROM visits GROUP BY dept;` возвращает зашумлённый результат;
   `SELECT * FROM visits` → `LDB01` с подсказкой.
2. После исчерпания бюджета → `LDB02`; после `kill -9` координатора расход бюджета не теряется.
3. Дорогой запрос → `LDB03` → инспектор одобряет в консоли → повтор с `laplace.approval` выполняется
   ровно один раз.
4. Аудит проверяется; ручная правка строки в PG → `verify` указывает разрыв.
5. 2 воркера, данные распределены, результат совпадает (до шума) с локальным режимом.
6. Grafana показывает метрики; CI зелёный.
7. Статистические тесты шума: среднее/дисперсия/χ² DLap в пределах допусков.
