#include <skutils/json_rpc.h>

#include <skutils/json_limits.h>

// the only translation unit that compiles Boost.JSON itself, no libboost_json is linked
#include <boost/json/src.hpp>

#include <cmath>

namespace skutils {
namespace json_rpc {

static constexpr std::string_view c_utf8ByteOrderMark = "\xEF\xBB\xBF";

boost::json::value parse( std::string_view _text, boost::system::error_code& _ec,
    boost::json::storage_ptr _storage ) {
    boost::json::parse_options options;
    options.max_depth = json_limits::MAX_NESTING_DEPTH;
    options.numbers = boost::json::number_precision::precise;
    if ( _text.starts_with( c_utf8ByteOrderMark ) )
        _text.remove_prefix( c_utf8ByteOrderMark.size() );
    return boost::json::parse( _text, _ec, std::move( _storage ), options );
}

std::string_view method_of( const boost::json::value& _call ) noexcept {
    if ( const boost::json::object* call = _call.if_object() )
        if ( const boost::json::value* method = call->if_contains( "method" ) )
            if ( const boost::json::string* name = method->if_string() )
                return *name;
    return {};
}

const boost::json::value* id_of( const boost::json::value& _call ) noexcept {
    const boost::json::object* call = _call.if_object();
    const boost::json::value* id = call ? call->if_contains( "id" ) : nullptr;
    const double* number = id ? id->if_double() : nullptr;
    return number && !std::isfinite( *number ) ? nullptr : id;
}

std::string error_answer( const boost::json::value& _id, int _code, std::string_view _message ) {
    boost::json::monotonic_resource resource;
    boost::json::object answer( &resource );
    answer["jsonrpc"] = "2.0";
    answer["id"] = _id;
    boost::json::object& error = answer["error"].emplace_object();
    error["code"] = _code;
    error["message"] = _message;
    return boost::json::serialize( answer );
}

};  // namespace json_rpc
};  // namespace skutils
