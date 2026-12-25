#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

#include "common/result.h"
#include "common/types.h"
#include "privacy/budget_ledger.h"

namespace ldb::catalog {

using privacy::Budget;
using privacy::DatasetId;
using TableId = std::uint64_t;

struct ColumnInfo {
  std::string name;
  DataType type = DataType::Int64;
  bool is_privacy_unit = false;
  // Contribution bounds [L, U] for SUM/AVG (SPEC §7.3). Required for those aggregates.
  std::optional<double> lower, upper;
  // Public domain of a categorical column (SPEC §7.5); enables GROUP BY without
  // private partition selection.
  std::optional<std::vector<Value>> public_domain;
};

struct TableInfo {
  TableId id = 0;
  std::string name;
  std::vector<ColumnInfo> columns;
  std::uint64_t row_count = 0;  // owner-only information
  enum class ImportStatus { Pending, Running, Done, Failed } import_status = ImportStatus::Pending;

  const ColumnInfo* column(std::string_view name) const;
  // A table without a privacy-unit column holds public data (SPEC §7.2 rule 5).
  const ColumnInfo* privacy_unit() const;
};

struct PolicyInfo {
  std::uint64_t max_epsilon_micro = 1'000'000;
  std::uint64_t auto_approve_epsilon_micro = 500'000;
  std::uint64_t default_epsilon_micro = 250'000;
  std::uint64_t default_delta_pico = 100'000;  // 1e-7
  std::uint32_t max_groups = 1;                 // k
  std::uint32_t max_rows = 10;                  // m
  std::uint64_t version = 0;
};

struct DatasetInfo {
  DatasetId id = 0;
  std::string name;
  std::string privacy_unit;  // column name shared by private tables
  Budget total;
  std::uint32_t shard_count = 1;
  double float_granularity = 0.01;
  enum class Status { Creating, Ready, Archived } status = Status::Ready;
  std::vector<TableInfo> tables;
  PolicyInfo policy;

  const TableInfo* table(std::string_view name) const;
};

struct CreateDatasetSpec {
  std::string name;
  std::string privacy_unit;
  Budget total;
  std::uint32_t shard_count = 1;
  double float_granularity = 0.01;
};

// The catalog on disk (data/catalog.json, SPEC §4.1). A change is written atomically before
// anyone sees it. Readers hold immutable snapshots, so a running query never meets a
// half-applied change.
class Catalog {
 public:
  static Result<std::unique_ptr<Catalog>> open(const std::filesystem::path& data_dir);

  Result<DatasetId> create_dataset(const CreateDatasetSpec& spec);
  // Creates or replaces a table definition (schema + privacy metadata).
  Result<TableId> put_table(DatasetId ds, TableInfo table);
  Result<> set_import_status(DatasetId ds, std::string_view table, TableInfo::ImportStatus st,
                             std::uint64_t row_count);
  Result<> set_policy(DatasetId ds, const PolicyInfo& policy);

  std::shared_ptr<const DatasetInfo> dataset(DatasetId id) const;
  std::shared_ptr<const DatasetInfo> dataset_by_name(std::string_view name) const;
  std::vector<std::shared_ptr<const DatasetInfo>> datasets() const;

  std::filesystem::path table_dir(DatasetId ds, std::string_view table) const;
  const std::filesystem::path& data_dir() const { return dir_; }

 private:
  explicit Catalog(std::filesystem::path dir) : dir_(std::move(dir)) {}
  Result<> save_locked() const;
  Result<> validate_table(const DatasetInfo& ds, const TableInfo& t) const;

  std::filesystem::path dir_;
  mutable std::shared_mutex mu_;
  std::map<DatasetId, std::shared_ptr<const DatasetInfo>> datasets_;
  DatasetId next_dataset_ = 1;
  TableId next_table_ = 1;
};

}  // namespace ldb::catalog
