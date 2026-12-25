#include "dist/proto_convert.h"

namespace ldb::dist {

namespace v1 = laplacedb::v1;

v1::ScalarValue to_proto(const Value& v) {
  v1::ScalarValue p;
  if (auto* b = std::get_if<bool>(&v)) p.set_bool_value(*b);
  else if (auto* i = std::get_if<std::int64_t>(&v)) p.set_int_value(*i);
  else if (auto* d = std::get_if<double>(&v)) p.set_double_value(*d);
  else if (auto* s = std::get_if<std::string>(&v)) p.set_string_value(*s);
  else if (auto* dt = std::get_if<Date>(&v)) p.set_date_days(dt->days);
  else p.set_is_null(true);
  return p;
}

Value from_proto(const v1::ScalarValue& p) {
  switch (p.kind_case()) {
    case v1::ScalarValue::kBoolValue: return p.bool_value();
    case v1::ScalarValue::kIntValue: return std::int64_t(p.int_value());
    case v1::ScalarValue::kDoubleValue: return p.double_value();
    case v1::ScalarValue::kStringValue: return p.string_value();
    case v1::ScalarValue::kDateDays: return Date{p.date_days()};
    default: return {};
  }
}

v1::FragmentRequest to_proto(const FragmentSpec& f) {
  v1::FragmentRequest r;
  r.set_query_id(f.query_id);
  r.set_dataset_id(f.dataset);
  r.set_sql(f.sql);
  r.set_max_groups(f.k);
  r.set_max_rows(f.m);
  switch (f.selection) {
    case privacy::SelectionMode::None: r.set_selection(v1::FragmentRequest::NONE); break;
    case privacy::SelectionMode::PublicDomain: r.set_selection(v1::FragmentRequest::PUBLIC_DOMAIN); break;
    case privacy::SelectionMode::Threshold: r.set_selection(v1::FragmentRequest::THRESHOLD); break;
  }
  for (const auto& t : f.domain) {
    auto* kt = r.add_domain();
    for (const auto& v : t) *kt->add_values() = to_proto(v);
  }
  for (const auto& a : f.aggs) {
    auto* b = r.add_aggs();
    b->set_granularity(a.granularity);
    b->set_lower_q(a.lower_q);
    b->set_upper_q(a.upper_q);
  }
  for (auto s : f.shards) r.add_shards(s);
  return r;
}

FragmentSpec from_proto(const v1::FragmentRequest& r) {
  FragmentSpec f;
  f.query_id = r.query_id();
  f.dataset = r.dataset_id();
  f.sql = r.sql();
  f.k = r.max_groups();
  f.m = r.max_rows();
  f.selection = r.selection() == v1::FragmentRequest::PUBLIC_DOMAIN ? privacy::SelectionMode::PublicDomain
                : r.selection() == v1::FragmentRequest::THRESHOLD   ? privacy::SelectionMode::Threshold
                                                                    : privacy::SelectionMode::None;
  for (const auto& kt : r.domain()) {
    std::vector<Value> t;
    for (const auto& v : kt.values()) t.push_back(from_proto(v));
    f.domain.push_back(std::move(t));
  }
  for (const auto& a : r.aggs()) f.aggs.push_back({a.granularity(), a.lower_q(), a.upper_q()});
  for (auto s : r.shards()) f.shards.push_back(s);
  return f;
}

}  // namespace ldb::dist
