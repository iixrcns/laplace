#pragma once

#include "common/types.h"
#include "dist/fragment.h"
#include "worker.pb.h"

namespace ldb::dist {

laplacedb::v1::ScalarValue to_proto(const Value& v);
Value from_proto(const laplacedb::v1::ScalarValue& v);

laplacedb::v1::FragmentRequest to_proto(const FragmentSpec& f);
FragmentSpec from_proto(const laplacedb::v1::FragmentRequest& r);

}  // namespace ldb::dist
