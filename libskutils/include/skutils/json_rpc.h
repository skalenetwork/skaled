#pragma once

#include <boost/json.hpp>

#include <string>
#include <string_view>

namespace skutils {
namespace json_rpc {

/// Strict parse, a leading UTF-8 byte order mark is skipped; fails with
/// boost::json::error::too_deep beyond json_limits::MAX_NESTING_DEPTH
boost::json::value parse( std::string_view _text, boost::system::error_code& _ec,
    boost::json::storage_ptr _storage = {} );

/// Empty unless the call is an object with a string "method"
std::string_view method_of( const boost::json::value& _call ) noexcept;

/// Null unless the call is an object with an "id"; a number beyond the range of double, which
/// could not be written back as a JSON number, is no id
const boost::json::value* id_of( const boost::json::value& _call ) noexcept;

std::string error_answer( const boost::json::value& _id, int _code, std::string_view _message );

};  // namespace json_rpc
};  // namespace skutils
