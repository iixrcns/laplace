#include "catalog/catalog.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <set>

#include "common/fs.h"

namespace ldb::catalog {

namespace fs = std::filesystem;
using json = nlohmann::json;

// lookups

const ColumnInfo* TableInfo::column(std::string_view n) const {
  for (const auto& c : columns)
    if (c.name == n) return &c;
  return nullptr;
}

const ColumnInfo* TableInfo::privacy_unit() const {
  for (const auto& c : columns)
    if (c.is_privacy_unit) return &c;
  return nullptr;
}

const TableInfo* DatasetInfo::table(std::string_view n) const {
  for (const auto& t : tables)
    if (t.name == n) return &t;
  return nullptr;
}

// JSON

namespace {

json value_to_json(const Value& v) {
  return std::visit(
      [](const auto& x) -> json {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, std::monostate>) return nullptr;
        else if constexpr (std::is_same_v<T, Date>) return format_date(x.days);
        else return x;
      },
      v);
}

Result<Value> value_from_json(const json& j, DataType t) {
  if (j.is_null()) return Value{};
  switch (t) {
    case DataType::Bool:
      if (j.is_boolean()) return Value{j.get<bool>()};
      break;
    case DataType::Int64:
      if (j.is_number_integer()) return Value{j.get<std::int64_t>()};
      break;
    case DataType::Float64:
      if (j.is_number()) return Value{j.get<double>()};
      break;
    case DataType::String:
      if (j.is_string()) return Value{j.get<std::string>()};
      break;
    case DataType::Date:
      if (j.is_string())
        if (auto d = parse_date(j.get<std::string>())) return Value{Date{*d}};
      break;
  }
  return err(Code::Corruption, std::format("catalog: bad {} value {}", type_name(t), j.dump()));
}

json table_to_json(const TableInfo& t) {
  json cols = json::array();
  for (const auto& c : t.columns) {
    json jc = {{"name", c.name}, {"type", type_name(c.type)}, {"privacy_unit", c.is_privacy_unit}};
    if (c.lower) jc["lower"] = *c.lower;
    if (c.upper) jc["upper"] = *c.upper;
    if (c.public_domain) {
      json d = json::array();
      for (const auto& v : *c.public_domain) d.push_back(value_to_json(v));
      jc["public_domain"] = d;
    }
    cols.push_back(jc);
  }
  return {{"id", t.id}, {"name", t.name}, {"row_count", t.row_count},
          {"import_status", static_cast<int>(t.import_status)}, {"columns", cols}};
}

json dataset_to_json(const DatasetInfo& d) {
  json tables = json::array();
  for (const auto& t : d.tables) tables.push_back(table_to_json(t));
  const auto& p = d.policy;
  return {{"id", d.id},
          {"name", d.name},
          {"privacy_unit", d.privacy_unit},
          {"epsilon_total_micro", d.total.eps_micro},
          {"delta_total_pico", d.total.delta_pico},
          {"shard_count", d.shard_count},
          {"float_granularity", d.float_granularity},
          {"status", static_cast<int>(d.status)},
          {"policy",
           {{"max_epsilon_micro", p.max_epsilon_micro},
            {"auto_approve_epsilon_micro", p.auto_approve_epsilon_micro},
            {"default_epsilon_micro", p.default_epsilon_micro},
            {"default_delta_pico", p.default_delta_pico},
            {"max_groups", p.max_groups},
            {"max_rows", p.max_rows},
            {"version", p.version}}},
          {"tables", tables}};
}

Result<DatasetInfo> dataset_from_json(const json& j) {
  DatasetInfo d;
  try {
    d.id = j.at("id").get<DatasetId>();
    d.name = j.at("name").get<std::string>();
    d.privacy_unit = j.at("privacy_unit").get<std::string>();
    d.total = {j.at("epsilon_total_micro").get<std::uint64_t>(), j.at("delta_total_pico").get<std::uint64_t>()};
    d.shard_count = j.at("shard_count").get<std::uint32_t>();
    d.float_granularity = j.at("float_granularity").get<double>();
    d.status = static_cast<DatasetInfo::Status>(j.at("status").get<int>());
    const auto& p = j.at("policy");
    d.policy = {p.at("max_epsilon_micro").get<std::uint64_t>(), p.at("auto_approve_epsilon_micro").get<std::uint64_t>(),
                p.at("default_epsilon_micro").get<std::uint64_t>(), p.at("default_delta_pico").get<std::uint64_t>(),
                p.at("max_groups").get<std::uint32_t>(), p.at("max_rows").get<std::uint32_t>(),
                p.at("version").get<std::uint64_t>()};
    for (const auto& jt : j.at("tables")) {
      TableInfo t;
      t.id = jt.at("id").get<TableId>();
      t.name = jt.at("name").get<std::string>();
      t.row_count = jt.at("row_count").get<std::uint64_t>();
      t.import_status = static_cast<TableInfo::ImportStatus>(jt.at("import_status").get<int>());
      for (const auto& jc : jt.at("columns")) {
        ColumnInfo c;
        c.name = jc.at("name").get<std::string>();
        auto type = parse_type_name(jc.at("type").get<std::string>());
        if (!type) return err(Code::Corruption, "catalog: unknown column type");
        c.type = *type;
        c.is_privacy_unit = jc.at("privacy_unit").get<bool>();
        if (jc.contains("lower")) c.lower = jc["lower"].get<double>();
        if (jc.contains("upper")) c.upper = jc["upper"].get<double>();
        if (jc.contains("public_domain")) {
          std::vector<Value> dom;
          for (const auto& jv : jc["public_domain"]) {
            auto v = value_from_json(jv, c.type);
            if (!v) return std::unexpected(v.error());
            dom.push_back(std::move(*v));
          }
          c.public_domain = std::move(dom);
        }
        t.columns.push_back(std::move(c));
      }
      d.tables.push_back(std::move(t));
    }
  } catch (const json::exception& e) {
    return err(Code::Corruption, std::format("catalog: {}", e.what()));
  }
  return d;
}

bool valid_identifier(std::string_view s) {
  if (s.empty() || s.size() > 63) return false;
  if (!(std::islower(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
  return std::ranges::all_of(s, [](unsigned char c) { return std::islower(c) || std::isdigit(c) || c == '_'; });
}

}  // namespace

// Catalog

Result<std::unique_ptr<Catalog>> Catalog::open(const fs::path& data_dir) {
  std::error_code ec;
  fs::create_directories(data_dir, ec);
  if (ec) return err(Code::IoError, std::format("create {}: {}", data_dir.string(), ec.message()));
  std::unique_ptr<Catalog> c(new Catalog(data_dir));
  const fs::path p = data_dir / "catalog.json";
  if (!fs::exists(p)) return c;
  auto text = read_text_file(p);
  if (!text) return std::unexpected(text.error());
  const json j = json::parse(*text, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return err(Code::Corruption, "catalog.json is not valid JSON");
  c->next_dataset_ = j.value("next_dataset", DatasetId{1});
  c->next_table_ = j.value("next_table", TableId{1});
  for (const auto& jd : j.value("datasets", json::array())) {
    auto d = dataset_from_json(jd);
    if (!d) return std::unexpected(d.error());
    const DatasetId id = d->id;
    c->datasets_[id] = std::make_shared<const DatasetInfo>(std::move(*d));
  }
  return c;
}

Result<> Catalog::save_locked() const {
  json ds = json::array();
  for (const auto& [id, d] : datasets_) ds.push_back(dataset_to_json(*d));
  const json j = {{"version", 1}, {"next_dataset", next_dataset_}, {"next_table", next_table_}, {"datasets", ds}};
  return write_file_atomic(dir_ / "catalog.json", j.dump(2));
}

Result<DatasetId> Catalog::create_dataset(const CreateDatasetSpec& spec) {
  if (!valid_identifier(spec.name))
    return err(Code::InvalidArgument, std::format("invalid dataset name \"{}\"", spec.name),
               "use lower-case letters, digits and _; start with a letter");
  if (!valid_identifier(spec.privacy_unit))
    return err(Code::InvalidArgument, std::format("invalid privacy unit column \"{}\"", spec.privacy_unit));
  if (spec.total.eps_micro == 0) return err(Code::InvalidArgument, "total epsilon must be positive");
  if (spec.shard_count == 0 || spec.shard_count > 1024) return err(Code::InvalidArgument, "shard_count must be 1..1024");
  if (!(spec.float_granularity > 0) || !std::isfinite(spec.float_granularity))
    return err(Code::InvalidArgument, "float granularity must be positive");

  std::unique_lock lock(mu_);
  for (const auto& [id, d] : datasets_)
    if (d->name == spec.name) return err(Code::InvalidArgument, std::format("dataset \"{}\" already exists", spec.name));
  auto d = std::make_shared<DatasetInfo>();
  d->id = next_dataset_++;
  d->name = spec.name;
  d->privacy_unit = spec.privacy_unit;
  d->total = spec.total;
  d->shard_count = spec.shard_count;
  d->float_granularity = spec.float_granularity;
  datasets_[d->id] = d;
  if (auto r = save_locked(); !r) {
    datasets_.erase(d->id);
    --next_dataset_;
    return std::unexpected(r.error());
  }
  return d->id;
}

Result<> Catalog::validate_table(const DatasetInfo& ds, const TableInfo& t) const {
  if (!valid_identifier(t.name)) return err(Code::InvalidArgument, std::format("invalid table name \"{}\"", t.name));
  if (t.columns.empty()) return err(Code::InvalidArgument, "table needs at least one column");
  std::set<std::string> seen;
  int units = 0;
  for (const auto& c : t.columns) {
    if (!valid_identifier(c.name)) return err(Code::InvalidArgument, std::format("invalid column name \"{}\"", c.name));
    if (!seen.insert(c.name).second) return err(Code::InvalidArgument, std::format("duplicate column \"{}\"", c.name));
    if (c.is_privacy_unit) {
      ++units;
      if (c.name != ds.privacy_unit)
        return err(Code::InvalidArgument,
                   std::format("privacy unit column must be named \"{}\" in this dataset", ds.privacy_unit));
    }
    if (c.lower || c.upper) {
      if (!c.lower || !c.upper) return err(Code::InvalidArgument, std::format("column {}: give both bounds", c.name));
      if (c.type != DataType::Int64 && c.type != DataType::Float64)
        return err(Code::InvalidArgument, std::format("column {}: bounds need a numeric column", c.name));
      if (!std::isfinite(*c.lower) || !std::isfinite(*c.upper) || *c.lower > *c.upper)
        return err(Code::InvalidArgument, std::format("column {}: need lower <= upper", c.name));
    }
    if (c.public_domain) {
      if (c.type == DataType::Float64)
        return err(Code::InvalidArgument, std::format("column {}: public domain needs a discrete type", c.name));
      if (c.public_domain->empty() || c.public_domain->size() > 10'000)
        return err(Code::InvalidArgument, std::format("column {}: public domain must have 1..10000 values", c.name));
      if (c.is_privacy_unit)
        return err(Code::InvalidArgument, "the privacy unit column cannot have a public domain");
    }
  }
  if (units > 1) return err(Code::InvalidArgument, "only one privacy unit column per table");
  if (units == 0 && t.column(ds.privacy_unit))
    return err(Code::InvalidArgument,
               std::format("column \"{}\" must be marked as the privacy unit", ds.privacy_unit));
  return {};
}

Result<TableId> Catalog::put_table(DatasetId ds, TableInfo table) {
  std::unique_lock lock(mu_);
  auto it = datasets_.find(ds);
  if (it == datasets_.end()) return err(Code::InvalidArgument, std::format("dataset {} not found", ds));
  LDB_TRY(validate_table(*it->second, table));
  auto next = std::make_shared<DatasetInfo>(*it->second);
  auto existing = std::ranges::find_if(next->tables, [&](const TableInfo& t) { return t.name == table.name; });
  TableId id;
  if (existing != next->tables.end()) {
    id = table.id = existing->id;
    *existing = std::move(table);
  } else {
    id = table.id = next_table_++;
    next->tables.push_back(std::move(table));
  }
  auto prev = it->second;
  it->second = next;
  if (auto r = save_locked(); !r) {
    it->second = prev;
    return std::unexpected(r.error());
  }
  return id;
}

Result<> Catalog::set_import_status(DatasetId ds, std::string_view table, TableInfo::ImportStatus st,
                                    std::uint64_t row_count) {
  std::unique_lock lock(mu_);
  auto it = datasets_.find(ds);
  if (it == datasets_.end()) return err(Code::InvalidArgument, std::format("dataset {} not found", ds));
  auto next = std::make_shared<DatasetInfo>(*it->second);
  auto t = std::ranges::find_if(next->tables, [&](const TableInfo& x) { return x.name == table; });
  if (t == next->tables.end()) return err(Code::UndefinedTable, std::format("table \"{}\" not found", table));
  t->import_status = st;
  t->row_count = row_count;
  auto prev = it->second;
  it->second = next;
  if (auto r = save_locked(); !r) {
    it->second = prev;
    return std::unexpected(r.error());
  }
  return {};
}

Result<> Catalog::set_policy(DatasetId ds, const PolicyInfo& policy) {
  if (policy.max_epsilon_micro == 0) return err(Code::InvalidArgument, "max epsilon per query must be positive");
  if (policy.default_epsilon_micro == 0 || policy.default_epsilon_micro > policy.max_epsilon_micro)
    return err(Code::InvalidArgument, "default epsilon must be in (0, max epsilon]");
  if (policy.max_groups == 0 || policy.max_rows == 0) return err(Code::InvalidArgument, "k and m must be >= 1");
  std::unique_lock lock(mu_);
  auto it = datasets_.find(ds);
  if (it == datasets_.end()) return err(Code::InvalidArgument, std::format("dataset {} not found", ds));
  if (policy.version != 0 && policy.version < it->second->policy.version)
    return {};  // stale snapshot from the control plane: ignore
  auto next = std::make_shared<DatasetInfo>(*it->second);
  next->policy = policy;
  if (policy.version == 0) next->policy.version = it->second->policy.version + 1;
  auto prev = it->second;
  it->second = next;
  if (auto r = save_locked(); !r) {
    it->second = prev;
    return std::unexpected(r.error());
  }
  return {};
}

std::shared_ptr<const DatasetInfo> Catalog::dataset(DatasetId id) const {
  std::shared_lock lock(mu_);
  auto it = datasets_.find(id);
  return it == datasets_.end() ? nullptr : it->second;
}

std::shared_ptr<const DatasetInfo> Catalog::dataset_by_name(std::string_view name) const {
  std::shared_lock lock(mu_);
  for (const auto& [id, d] : datasets_)
    if (d->name == name) return d;
  return nullptr;
}

std::vector<std::shared_ptr<const DatasetInfo>> Catalog::datasets() const {
  std::shared_lock lock(mu_);
  std::vector<std::shared_ptr<const DatasetInfo>> out;
  for (const auto& [id, d] : datasets_) out.push_back(d);
  return out;
}

fs::path Catalog::table_dir(DatasetId ds, std::string_view table) const {
  return dir_ / "datasets" / std::to_string(ds) / std::string(table);
}

}  // namespace ldb::catalog
