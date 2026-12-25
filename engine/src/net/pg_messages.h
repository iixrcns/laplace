#pragma once

// PostgreSQL protocol v3, encoding and decoding only. std::string is the byte buffer.
// Sockets live in pg_server.h.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "common/result.h"
#include "common/types.h"
#include "server/query_handler.h"

namespace ldb::net::pg {

using Bytes = std::string;

constexpr std::uint32_t kMaxMessageLen = 64u * 1024u * 1024u;  // body limit, bytes
constexpr std::uint32_t kMaxStartupLen = 10000;                // as in PostgreSQL

constexpr std::int32_t kProtocolV3 = 196608;  // 3.0
constexpr std::int32_t kSslRequestCode = 80877103;
constexpr std::int32_t kGssEncRequestCode = 80877104;
constexpr std::int32_t kCancelRequestCode = 80877102;

// Type OIDs (SPEC §8).
constexpr std::int32_t kOidBool = 16;
constexpr std::int32_t kOidInt8 = 20;
constexpr std::int32_t kOidText = 25;
constexpr std::int32_t kOidFloat8 = 701;
constexpr std::int32_t kOidDate = 1082;

std::int32_t type_oid(DataType t);
std::int16_t type_size(DataType t);  // pg_type.typlen

// Text representation of a non-NULL value (bool t/f, shortest round-trip double, ISO date).
std::string text_value(const Value& v);

// Big-endian primitives

void put_i16(Bytes& out, std::int16_t v);
void put_i32(Bytes& out, std::int32_t v);
void put_cstr(Bytes& out, std::string_view s);

// Bounds-checked reader; every accessor fails with Code::InvalidArgument on truncation.
class Reader {
 public:
  explicit Reader(std::string_view data) : d_(data) {}
  Result<std::uint8_t> u8();
  Result<std::int16_t> i16();
  Result<std::int32_t> i32();
  Result<std::string_view> cstr();
  Result<std::string_view> bytes(std::size_t n);
  std::size_t remaining() const { return d_.size() - pos_; }

 private:
  std::string_view d_;
  std::size_t pos_ = 0;
};

// Backend messages (each returns a complete message including the type byte)

Bytes auth_ok();
Bytes auth_cleartext_password();
Bytes parameter_status(std::string_view name, std::string_view value);
Bytes backend_key_data(std::int32_t pid, std::int32_t secret);
Bytes ready_for_query(char status = 'I');
Bytes row_description(const std::vector<server::ResultColumn>& cols);
Bytes data_row(const std::vector<Value>& row);
Bytes command_complete(std::string_view tag);
Bytes empty_query_response();
Bytes parse_complete();
Bytes bind_complete();
Bytes close_complete();
Bytes no_data();
Bytes parameter_description(const std::vector<std::int32_t>& oids = {});
Bytes notice_response(std::string_view message);
// Fields S, V, C, M and (if non-empty) H.
Bytes error_response(std::string_view severity, std::string_view sqlstate, std::string_view message,
                     std::string_view hint = {});

// Frontend messages: startup phase

struct SslRequest {};
struct GssEncRequest {};
struct CancelRequest {
  std::int32_t pid = 0;
  std::int32_t secret = 0;
};
struct StartupMessage {
  std::int32_t version = kProtocolV3;
  std::map<std::string, std::string> params;
  std::string user() const;      // "user" parameter
  std::string database() const;  // "database", defaulting to user
};
using StartupPacket = std::variant<SslRequest, GssEncRequest, CancelRequest, StartupMessage>;

// `body` is the packet without its 4-byte length prefix (starts with the request code).
Result<StartupPacket> decode_startup(std::string_view body);

// Frontend messages: regular phase (bodies, without type byte and length)

struct ParseMsg {
  std::string name;
  std::string sql;
  std::vector<std::int32_t> param_oids;
};
struct BindMsg {
  std::string portal;
  std::string statement;
  std::vector<std::int16_t> param_formats;
  std::vector<std::optional<std::string>> params;  // nullopt = NULL
  std::vector<std::int16_t> result_formats;
};
struct DescribeMsg {  // also used for Close
  char kind = 'S';    // 'S' statement, 'P' portal
  std::string name;
};
struct ExecuteMsg {
  std::string portal;
  std::int32_t max_rows = 0;
};

Result<std::string> decode_password(std::string_view body);
Result<std::string> decode_query(std::string_view body);
Result<ParseMsg> decode_parse(std::string_view body);
Result<BindMsg> decode_bind(std::string_view body);
Result<DescribeMsg> decode_describe_or_close(std::string_view body);
Result<ExecuteMsg> decode_execute(std::string_view body);

// Encoders for the frontend side (used by tests as a minimal client).
Bytes frame(char type, std::string_view body);

}  // namespace ldb::net::pg
