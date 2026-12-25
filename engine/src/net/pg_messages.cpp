#include "net/pg_messages.h"

#include <charconv>
#include <cmath>
#include <cstring>

namespace ldb::net::pg {

namespace {

Error malformed(std::string what) {
  return Error{Code::InvalidArgument, "malformed protocol message: " + std::move(what), {}};
}

}  // namespace

std::int32_t type_oid(DataType t) {
  switch (t) {
    case DataType::Bool: return kOidBool;
    case DataType::Int64: return kOidInt8;
    case DataType::Float64: return kOidFloat8;
    case DataType::String: return kOidText;
    case DataType::Date: return kOidDate;
  }
  return kOidText;
}

std::int16_t type_size(DataType t) {
  switch (t) {
    case DataType::Bool: return 1;
    case DataType::Int64: return 8;
    case DataType::Float64: return 8;
    case DataType::String: return -1;
    case DataType::Date: return 4;
  }
  return -1;
}

std::string text_value(const Value& v) {
  struct V {
    std::string operator()(std::monostate) const { return {}; }
    std::string operator()(bool b) const { return b ? "t" : "f"; }
    std::string operator()(std::int64_t i) const {
      char buf[32];
      auto r = std::to_chars(buf, buf + sizeof buf, i);
      return std::string(buf, r.ptr);
    }
    std::string operator()(double d) const {
      if (std::isnan(d)) return "NaN";
      if (std::isinf(d)) return d > 0 ? "Infinity" : "-Infinity";
      char buf[64];
      auto r = std::to_chars(buf, buf + sizeof buf, d);
      return std::string(buf, r.ptr);
    }
    std::string operator()(const std::string& s) const { return s; }
    std::string operator()(Date d) const { return format_date(d.days); }
  };
  return std::visit(V{}, v);
}

void put_i16(Bytes& out, std::int16_t v) {
  auto u = static_cast<std::uint16_t>(v);
  out.push_back(static_cast<char>(u >> 8));
  out.push_back(static_cast<char>(u & 0xff));
}

void put_i32(Bytes& out, std::int32_t v) {
  auto u = static_cast<std::uint32_t>(v);
  for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<char>((u >> s) & 0xff));
}

void put_cstr(Bytes& out, std::string_view s) {
  out.append(s);
  out.push_back('\0');
}

Result<std::uint8_t> Reader::u8() {
  if (remaining() < 1) return std::unexpected(malformed("truncated"));
  return static_cast<std::uint8_t>(d_[pos_++]);
}

Result<std::int16_t> Reader::i16() {
  if (remaining() < 2) return std::unexpected(malformed("truncated"));
  auto u = static_cast<std::uint16_t>((static_cast<std::uint8_t>(d_[pos_]) << 8) |
                                      static_cast<std::uint8_t>(d_[pos_ + 1]));
  pos_ += 2;
  return static_cast<std::int16_t>(u);
}

Result<std::int32_t> Reader::i32() {
  if (remaining() < 4) return std::unexpected(malformed("truncated"));
  std::uint32_t u = 0;
  for (int i = 0; i < 4; ++i) u = (u << 8) | static_cast<std::uint8_t>(d_[pos_ + i]);
  pos_ += 4;
  return static_cast<std::int32_t>(u);
}

Result<std::string_view> Reader::cstr() {
  auto end = d_.find('\0', pos_);
  if (end == std::string_view::npos) return std::unexpected(malformed("unterminated string"));
  auto s = d_.substr(pos_, end - pos_);
  pos_ = end + 1;
  return s;
}

Result<std::string_view> Reader::bytes(std::size_t n) {
  if (remaining() < n) return std::unexpected(malformed("truncated"));
  auto s = d_.substr(pos_, n);
  pos_ += n;
  return s;
}

Bytes frame(char type, std::string_view body) {
  Bytes out;
  out.reserve(body.size() + 5);
  out.push_back(type);
  put_i32(out, static_cast<std::int32_t>(body.size() + 4));
  out.append(body);
  return out;
}

Bytes auth_ok() {
  Bytes b;
  put_i32(b, 0);
  return frame('R', b);
}

Bytes auth_cleartext_password() {
  Bytes b;
  put_i32(b, 3);
  return frame('R', b);
}

Bytes parameter_status(std::string_view name, std::string_view value) {
  Bytes b;
  put_cstr(b, name);
  put_cstr(b, value);
  return frame('S', b);
}

Bytes backend_key_data(std::int32_t pid, std::int32_t secret) {
  Bytes b;
  put_i32(b, pid);
  put_i32(b, secret);
  return frame('K', b);
}

Bytes ready_for_query(char status) { return frame('Z', std::string(1, status)); }

Bytes row_description(const std::vector<server::ResultColumn>& cols) {
  Bytes b;
  put_i16(b, static_cast<std::int16_t>(cols.size()));
  for (const auto& c : cols) {
    put_cstr(b, c.name);
    put_i32(b, 0);  // table oid
    put_i16(b, 0);  // column attribute number
    put_i32(b, type_oid(c.type));
    put_i16(b, type_size(c.type));
    put_i32(b, -1);  // type modifier
    put_i16(b, 0);   // text format
  }
  return frame('T', b);
}

Bytes data_row(const std::vector<Value>& row) {
  Bytes b;
  put_i16(b, static_cast<std::int16_t>(row.size()));
  for (const auto& v : row) {
    if (is_null(v)) {
      put_i32(b, -1);
    } else {
      auto s = text_value(v);
      put_i32(b, static_cast<std::int32_t>(s.size()));
      b.append(s);
    }
  }
  return frame('D', b);
}

Bytes command_complete(std::string_view tag) {
  Bytes b;
  put_cstr(b, tag);
  return frame('C', b);
}

Bytes empty_query_response() { return frame('I', {}); }
Bytes parse_complete() { return frame('1', {}); }
Bytes bind_complete() { return frame('2', {}); }
Bytes close_complete() { return frame('3', {}); }
Bytes no_data() { return frame('n', {}); }

Bytes parameter_description(const std::vector<std::int32_t>& oids) {
  Bytes b;
  put_i16(b, static_cast<std::int16_t>(oids.size()));
  for (auto o : oids) put_i32(b, o);
  return frame('t', b);
}

namespace {
Bytes diagnostic(char type, std::string_view severity, std::string_view sqlstate,
                 std::string_view message, std::string_view hint) {
  Bytes b;
  b.push_back('S');
  put_cstr(b, severity);
  b.push_back('V');
  put_cstr(b, severity);
  b.push_back('C');
  put_cstr(b, sqlstate);
  b.push_back('M');
  put_cstr(b, message);
  if (!hint.empty()) {
    b.push_back('H');
    put_cstr(b, hint);
  }
  b.push_back('\0');
  return frame(type, b);
}
}  // namespace

Bytes notice_response(std::string_view message) {
  return diagnostic('N', "NOTICE", "00000", message, {});
}

Bytes error_response(std::string_view severity, std::string_view sqlstate, std::string_view message,
                     std::string_view hint) {
  return diagnostic('E', severity, sqlstate, message, hint);
}

std::string StartupMessage::user() const {
  auto it = params.find("user");
  return it == params.end() ? std::string{} : it->second;
}

std::string StartupMessage::database() const {
  auto it = params.find("database");
  return it == params.end() || it->second.empty() ? user() : it->second;
}

Result<StartupPacket> decode_startup(std::string_view body) {
  Reader r(body);
  auto code = r.i32();
  if (!code) return std::unexpected(code.error());
  if (*code == kSslRequestCode) return StartupPacket{SslRequest{}};
  if (*code == kGssEncRequestCode) return StartupPacket{GssEncRequest{}};
  if (*code == kCancelRequestCode) {
    auto pid = r.i32();
    if (!pid) return std::unexpected(pid.error());
    auto secret = r.i32();
    if (!secret) return std::unexpected(secret.error());
    return StartupPacket{CancelRequest{*pid, *secret}};
  }
  if ((*code >> 16) != 3) {
    return err(Code::InvalidArgument,
               "unsupported frontend protocol " + std::to_string(*code >> 16) + "." +
                   std::to_string(*code & 0xffff));
  }
  StartupMessage m;
  m.version = *code;
  for (;;) {
    auto key = r.cstr();
    if (!key) return std::unexpected(key.error());
    if (key->empty()) break;
    auto val = r.cstr();
    if (!val) return std::unexpected(val.error());
    m.params[std::string(*key)] = std::string(*val);
  }
  if (m.user().empty()) return err(Code::InvalidArgument, "no PostgreSQL user name specified in startup packet");
  return StartupPacket{std::move(m)};
}

namespace {
Result<void> expect_end(const Reader& r) {
  if (r.remaining() != 0) return err(Code::InvalidArgument, "malformed protocol message: trailing bytes");
  return {};
}
}  // namespace

Result<std::string> decode_password(std::string_view body) {
  Reader r(body);
  auto s = r.cstr();
  if (!s) return std::unexpected(s.error());
  LDB_TRY(expect_end(r));
  return std::string(*s);
}

Result<std::string> decode_query(std::string_view body) { return decode_password(body); }

Result<ParseMsg> decode_parse(std::string_view body) {
  Reader r(body);
  ParseMsg m;
  auto name = r.cstr();
  if (!name) return std::unexpected(name.error());
  auto sql = r.cstr();
  if (!sql) return std::unexpected(sql.error());
  m.name = *name;
  m.sql = *sql;
  auto n = r.i16();
  if (!n) return std::unexpected(n.error());
  if (*n < 0) return std::unexpected(malformed("negative parameter count"));
  for (int i = 0; i < *n; ++i) {
    auto o = r.i32();
    if (!o) return std::unexpected(o.error());
    m.param_oids.push_back(*o);
  }
  LDB_TRY(expect_end(r));
  return m;
}

Result<BindMsg> decode_bind(std::string_view body) {
  Reader r(body);
  BindMsg m;
  auto portal = r.cstr();
  if (!portal) return std::unexpected(portal.error());
  auto stmt = r.cstr();
  if (!stmt) return std::unexpected(stmt.error());
  m.portal = *portal;
  m.statement = *stmt;

  auto nf = r.i16();
  if (!nf) return std::unexpected(nf.error());
  if (*nf < 0) return std::unexpected(malformed("negative format count"));
  for (int i = 0; i < *nf; ++i) {
    auto f = r.i16();
    if (!f) return std::unexpected(f.error());
    m.param_formats.push_back(*f);
  }
  auto np = r.i16();
  if (!np) return std::unexpected(np.error());
  if (*np < 0) return std::unexpected(malformed("negative parameter count"));
  for (int i = 0; i < *np; ++i) {
    auto len = r.i32();
    if (!len) return std::unexpected(len.error());
    if (*len == -1) {
      m.params.emplace_back(std::nullopt);
    } else if (*len < 0) {
      return std::unexpected(malformed("negative parameter length"));
    } else {
      auto v = r.bytes(static_cast<std::size_t>(*len));
      if (!v) return std::unexpected(v.error());
      m.params.emplace_back(std::string(*v));
    }
  }
  auto nr = r.i16();
  if (!nr) return std::unexpected(nr.error());
  if (*nr < 0) return std::unexpected(malformed("negative format count"));
  for (int i = 0; i < *nr; ++i) {
    auto f = r.i16();
    if (!f) return std::unexpected(f.error());
    m.result_formats.push_back(*f);
  }
  LDB_TRY(expect_end(r));
  return m;
}

Result<DescribeMsg> decode_describe_or_close(std::string_view body) {
  Reader r(body);
  auto k = r.u8();
  if (!k) return std::unexpected(k.error());
  if (*k != 'S' && *k != 'P') return std::unexpected(malformed("invalid describe/close target"));
  auto name = r.cstr();
  if (!name) return std::unexpected(name.error());
  LDB_TRY(expect_end(r));
  return DescribeMsg{static_cast<char>(*k), std::string(*name)};
}

Result<ExecuteMsg> decode_execute(std::string_view body) {
  Reader r(body);
  auto portal = r.cstr();
  if (!portal) return std::unexpected(portal.error());
  auto max = r.i32();
  if (!max) return std::unexpected(max.error());
  LDB_TRY(expect_end(r));
  return ExecuteMsg{std::string(*portal), *max};
}

}  // namespace ldb::net::pg
