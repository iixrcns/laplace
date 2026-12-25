#include "net/pg_messages.h"

#include <gtest/gtest.h>

#include <limits>

namespace ldb::net::pg {
namespace {

std::string body_of(const Bytes& msg) { return msg.substr(5); }

std::int32_t be32(const std::string& s, std::size_t off) {
  std::uint32_t u = 0;
  for (int i = 0; i < 4; ++i) u = (u << 8) | static_cast<std::uint8_t>(s[off + i]);
  return static_cast<std::int32_t>(u);
}

TEST(PgMessages, FrameLengthIncludesItself) {
  auto m = auth_ok();
  ASSERT_EQ(m.size(), 9u);
  EXPECT_EQ(m[0], 'R');
  EXPECT_EQ(be32(m, 1), 8);
  EXPECT_EQ(be32(m, 5), 0);
  EXPECT_EQ(be32(auth_cleartext_password(), 5), 3);
}

TEST(PgMessages, ReadyForQueryAndSimpleMessages) {
  EXPECT_EQ(ready_for_query('I'), std::string("Z\0\0\0\5I", 6));
  EXPECT_EQ(empty_query_response(), std::string("I\0\0\0\4", 5));
  EXPECT_EQ(no_data(), std::string("n\0\0\0\4", 5));
  EXPECT_EQ(parse_complete()[0], '1');
  EXPECT_EQ(bind_complete()[0], '2');
  EXPECT_EQ(close_complete()[0], '3');
  EXPECT_EQ(parameter_description(), std::string("t\0\0\0\6\0\0", 7));
}

TEST(PgMessages, TextValues) {
  EXPECT_EQ(text_value(Value{true}), "t");
  EXPECT_EQ(text_value(Value{false}), "f");
  EXPECT_EQ(text_value(Value{std::int64_t{-42}}), "-42");
  EXPECT_EQ(text_value(Value{std::numeric_limits<std::int64_t>::min()}), "-9223372036854775808");
  EXPECT_EQ(text_value(Value{0.1}), "0.1");
  EXPECT_EQ(text_value(Value{1.0 / 3.0}), "0.3333333333333333");
  EXPECT_EQ(text_value(Value{std::numeric_limits<double>::infinity()}), "Infinity");
  EXPECT_EQ(text_value(Value{-std::numeric_limits<double>::infinity()}), "-Infinity");
  EXPECT_EQ(text_value(Value{std::numeric_limits<double>::quiet_NaN()}), "NaN");
  EXPECT_EQ(text_value(Value{std::string("héllo")}), "héllo");
  EXPECT_EQ(text_value(Value{Date{0}}), "1970-01-01");
}

TEST(PgMessages, TypeOids) {
  EXPECT_EQ(type_oid(DataType::Bool), 16);
  EXPECT_EQ(type_oid(DataType::Int64), 20);
  EXPECT_EQ(type_oid(DataType::Float64), 701);
  EXPECT_EQ(type_oid(DataType::String), 25);
  EXPECT_EQ(type_oid(DataType::Date), 1082);
}

TEST(PgMessages, RowDescriptionLayout) {
  auto m = row_description({{"a", DataType::Int64}, {"bb", DataType::String}});
  ASSERT_EQ(m[0], 'T');
  EXPECT_EQ(be32(m, 1), static_cast<std::int32_t>(m.size() - 1));
  auto body = body_of(m);
  Reader r(body);
  EXPECT_EQ(*r.i16(), 2);
  EXPECT_EQ(*r.cstr(), "a");
  EXPECT_EQ(*r.i32(), 0);
  EXPECT_EQ(*r.i16(), 0);
  EXPECT_EQ(*r.i32(), 20);
  EXPECT_EQ(*r.i16(), 8);
  EXPECT_EQ(*r.i32(), -1);
  EXPECT_EQ(*r.i16(), 0);
  EXPECT_EQ(*r.cstr(), "bb");
}

TEST(PgMessages, DataRowWithNull) {
  auto m = data_row({Value{std::int64_t{7}}, Value{}, Value{std::string("xy")}});
  ASSERT_EQ(m[0], 'D');
  auto body = body_of(m);
  Reader r(body);
  EXPECT_EQ(*r.i16(), 3);
  EXPECT_EQ(*r.i32(), 1);
  EXPECT_EQ(*r.bytes(1), "7");
  EXPECT_EQ(*r.i32(), -1);
  EXPECT_EQ(*r.i32(), 2);
  EXPECT_EQ(*r.bytes(2), "xy");
  EXPECT_EQ(r.remaining(), 0u);
}

TEST(PgMessages, ErrorResponseFields) {
  auto m = error_response("ERROR", "LDB01", "bad", "try this");
  ASSERT_EQ(m[0], 'E');
  auto body = body_of(m);
  Reader r(body);
  std::map<char, std::string> f;
  for (;;) {
    auto t = *r.u8();
    if (t == 0) break;
    f[static_cast<char>(t)] = std::string(*r.cstr());
  }
  EXPECT_EQ(f['S'], "ERROR");
  EXPECT_EQ(f['V'], "ERROR");
  EXPECT_EQ(f['C'], "LDB01");
  EXPECT_EQ(f['M'], "bad");
  EXPECT_EQ(f['H'], "try this");
  auto nohint = error_response("FATAL", "28P01", "x");
  EXPECT_EQ(nohint.find('H', 5), std::string::npos);
}

std::string startup_body(std::int32_t code, std::initializer_list<std::pair<const char*, const char*>> kv) {
  std::string b;
  put_i32(b, code);
  for (auto& [k, v] : kv) {
    put_cstr(b, k);
    put_cstr(b, v);
  }
  b.push_back('\0');
  return b;
}

TEST(PgMessages, StartupMessage) {
  auto p = decode_startup(startup_body(kProtocolV3, {{"user", "alice"}, {"application_name", "x"}}));
  ASSERT_TRUE(p);
  auto& s = std::get<StartupMessage>(*p);
  EXPECT_EQ(s.user(), "alice");
  EXPECT_EQ(s.database(), "alice");  // defaults to user
  EXPECT_EQ(s.params.at("application_name"), "x");
  auto p2 = decode_startup(startup_body(kProtocolV3, {{"user", "u"}, {"database", "db"}}));
  EXPECT_EQ(std::get<StartupMessage>(*p2).database(), "db");
}

TEST(PgMessages, SslGssCancelRequests) {
  std::string b;
  put_i32(b, kSslRequestCode);
  EXPECT_TRUE(std::holds_alternative<SslRequest>(*decode_startup(b)));
  b.clear();
  put_i32(b, kGssEncRequestCode);
  EXPECT_TRUE(std::holds_alternative<GssEncRequest>(*decode_startup(b)));
  b.clear();
  put_i32(b, kCancelRequestCode);
  put_i32(b, 12);
  put_i32(b, -5);
  auto c = std::get<CancelRequest>(*decode_startup(b));
  EXPECT_EQ(c.pid, 12);
  EXPECT_EQ(c.secret, -5);
}

TEST(PgMessages, StartupMalformed) {
  EXPECT_FALSE(decode_startup(""));
  EXPECT_FALSE(decode_startup(std::string("\0\3", 2)));
  EXPECT_FALSE(decode_startup(startup_body(kProtocolV3, {})));              // no user
  EXPECT_FALSE(decode_startup(startup_body(2 << 16, {{"user", "u"}})));     // protocol 2
  std::string trunc = startup_body(kProtocolV3, {{"user", "u"}});
  trunc.resize(trunc.size() - 3);                                           // cut off
  EXPECT_FALSE(decode_startup(trunc));
  std::string cancel;
  put_i32(cancel, kCancelRequestCode);
  put_i32(cancel, 1);
  EXPECT_FALSE(decode_startup(cancel));                                     // missing secret
}

TEST(PgMessages, PasswordAndQuery) {
  EXPECT_EQ(*decode_password(std::string("secret\0", 7)), "secret");
  EXPECT_FALSE(decode_password("no terminator"));
  EXPECT_FALSE(decode_password(std::string("a\0b", 3)));  // trailing bytes
  EXPECT_EQ(*decode_query(std::string("select 1\0", 9)), "select 1");
}

TEST(PgMessages, ParseRoundTrip) {
  std::string b;
  put_cstr(b, "s1");
  put_cstr(b, "select 1");
  put_i16(b, 2);
  put_i32(b, 23);
  put_i32(b, 25);
  auto m = decode_parse(b);
  ASSERT_TRUE(m);
  EXPECT_EQ(m->name, "s1");
  EXPECT_EQ(m->sql, "select 1");
  EXPECT_EQ(m->param_oids, (std::vector<std::int32_t>{23, 25}));
  EXPECT_FALSE(decode_parse(b.substr(0, b.size() - 1)));
}

TEST(PgMessages, BindRoundTrip) {
  std::string b;
  put_cstr(b, "p");
  put_cstr(b, "s");
  put_i16(b, 1);
  put_i16(b, 0);
  put_i16(b, 2);
  put_i32(b, 3);
  b += "abc";
  put_i32(b, -1);
  put_i16(b, 1);
  put_i16(b, 0);
  auto m = decode_bind(b);
  ASSERT_TRUE(m);
  EXPECT_EQ(m->portal, "p");
  EXPECT_EQ(m->statement, "s");
  ASSERT_EQ(m->params.size(), 2u);
  EXPECT_EQ(*m->params[0], "abc");
  EXPECT_FALSE(m->params[1].has_value());
  EXPECT_EQ(m->result_formats, (std::vector<std::int16_t>{0}));
}

TEST(PgMessages, BindMalformed) {
  std::string b;
  put_cstr(b, "");
  put_cstr(b, "");
  put_i16(b, 0);
  put_i16(b, 1);
  put_i32(b, 100);  // claims 100 bytes, has none
  EXPECT_FALSE(decode_bind(b));
  std::string neg;
  put_cstr(neg, "");
  put_cstr(neg, "");
  put_i16(neg, -1);
  EXPECT_FALSE(decode_bind(neg));
  std::string neglen;
  put_cstr(neglen, "");
  put_cstr(neglen, "");
  put_i16(neglen, 0);
  put_i16(neglen, 1);
  put_i32(neglen, -7);
  EXPECT_FALSE(decode_bind(neglen));
}

TEST(PgMessages, DescribeCloseExecute) {
  auto d = decode_describe_or_close(std::string("Sname\0", 6));
  ASSERT_TRUE(d);
  EXPECT_EQ(d->kind, 'S');
  EXPECT_EQ(d->name, "name");
  EXPECT_EQ(decode_describe_or_close(std::string("P\0", 2))->kind, 'P');
  EXPECT_FALSE(decode_describe_or_close(std::string("Xa\0", 3)));
  EXPECT_FALSE(decode_describe_or_close(""));

  std::string e;
  put_cstr(e, "portal");
  put_i32(e, 10);
  auto x = decode_execute(e);
  ASSERT_TRUE(x);
  EXPECT_EQ(x->portal, "portal");
  EXPECT_EQ(x->max_rows, 10);
  EXPECT_FALSE(decode_execute("portal"));
}

TEST(PgMessages, ReaderBounds) {
  Reader r(std::string_view("\x01", 1));
  EXPECT_FALSE(r.i16());
  EXPECT_TRUE(r.u8());
  EXPECT_FALSE(r.u8());
  EXPECT_FALSE(r.i32());
  EXPECT_FALSE(r.cstr());
  EXPECT_FALSE(r.bytes(1));
}

}  // namespace
}  // namespace ldb::net::pg
