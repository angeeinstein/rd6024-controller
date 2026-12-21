// Values from a URL query ("from_s=0&to_s=3600&channels=out1.v,out1.i"), for the firmware's GET
// endpoints: found, absent, or refused, never silently cut. Pure: no heap.
#pragma once

#include <cstddef>

namespace rdc {

enum class QueryStatus : unsigned char {
  absent,    // the key is not in the query
  ok,
  too_long,  // the value does not fit the buffer: refuse it (422), never take it as absent
  bad,       // query_number: not a number, not finite, or out of range
};

// The value of `key`, URL-decoded (%XX and '+'), into out (always terminated). query may be
// nullptr or empty. A key without '=' is absent.
QueryStatus query_get(const char* query, const char* key, char* out, size_t size);

// A number in [lo, hi] (finite). out is set only for ok.
QueryStatus query_number(const char* query, const char* key, double lo, double hi, double& out);

}  // namespace rdc
