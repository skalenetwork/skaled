#include <skutils/http_pg.h>
#include <skutils/json_limits.h>
#include <skutils/json_rpc.h>

#include <boost/test/unit_test.hpp>

#include <jsonrpccpp/client/connectors/httpclient.h>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <string>
#include <thread>
#include <vector>

// Parsing of JSON RPC requests with Boost.JSON, and the proxygen HTTP server on top of it

namespace {

using skutils::json_rpc::error_answer;
using skutils::json_rpc::id_of;
using skutils::json_rpc::method_of;

std::string nested( size_t depth ) {
    return std::string( depth, '[' ) + std::string( depth, ']' );
}

boost::system::error_code parseError( std::string_view text ) {
    boost::system::error_code ec;
    skutils::json_rpc::parse( text, ec );
    return ec;
}

boost::json::value parsed( std::string_view text ) {
    boost::system::error_code ec;
    boost::json::value value = skutils::json_rpc::parse( text, ec );
    BOOST_REQUIRE_MESSAGE( !ec, std::string( text.substr( 0, 80 ) ) + ": " + ec.message() );
    return value;
}

int freeLocalPort() {
    const int fd = ::socket( AF_INET, SOCK_STREAM, 0 );
    BOOST_REQUIRE( fd >= 0 );
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    socklen_t length = sizeof( address );
    BOOST_REQUIRE_EQUAL( ::bind( fd, reinterpret_cast< sockaddr* >( &address ), length ), 0 );
    BOOST_REQUIRE_EQUAL(
        ::getsockname( fd, reinterpret_cast< sockaddr* >( &address ), &length ), 0 );
    ::close( fd );
    return ntohs( address.sin_port );
}

bool canConnectTo( int port ) {
    const int fd = ::socket( AF_INET, SOCK_STREAM, 0 );
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    address.sin_port = htons( port );
    const bool isConnected =
        ::connect( fd, reinterpret_cast< sockaddr* >( &address ), sizeof( address ) ) == 0;
    ::close( fd );
    return isConnected;
}

// A proxygen server whose handler is the test's, and a client that posts bodies as they are
struct PgServerFixture {
    const int port = freeLocalPort();
    std::atomic_size_t callCount{ 0 };
    std::string lastRequest, lastOrigin;
    skutils::http_pg::pg_on_request_handler_t handler;
    skutils::http_pg::wrapped_proxygen_server_handle server = skutils::http_pg::pg_start(
        [this]( const boost::json::value& request, const std::string& origin, int /*ipVer*/,
            const std::string& /*dstAddress*/, int /*dstPort*/ ) {
            ++callCount;
            lastRequest = boost::json::serialize( request );
            lastOrigin = origin;
            return handler( request, origin, 4, "", 0 );
        },
        skutils::http_pg::pg_accumulate_entry{ 4, "127.0.0.1", port, "", "", "" }, 2, 2 );
    jsonrpc::HttpClient client{ "http://127.0.0.1:" + std::to_string( port ) };

    PgServerFixture() {
        // the server starts to listen in its own thread
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 30 );
        while ( !canConnectTo( port ) ) {
            BOOST_REQUIRE( std::chrono::steady_clock::now() < deadline );
            std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
        }
    }
    ~PgServerFixture() { skutils::http_pg::pg_stop( server ); }

    // the client reports every HTTP status other than 200 as an exception whose message ends
    // with the body
    std::string post( const std::string& body, bool& isHttpError ) {
        std::string answer;
        isHttpError = false;
        try {
            client.SendRPCMessage( body, answer );
        } catch ( const jsonrpc::JsonRpcException& ex ) {
            isHttpError = true;
            answer = ex.GetMessage().substr( ex.GetMessage().find( '{' ) );
        }
        return answer;
    }
    std::string post( const std::string& body ) {
        bool isHttpError = false;
        const std::string answer = post( body, isHttpError );
        BOOST_REQUIRE_MESSAGE( !isHttpError, answer );
        return answer;
    }
};

}  // namespace

BOOST_AUTO_TEST_SUITE( SkUtils )
BOOST_AUTO_TEST_SUITE( json_rpc )

BOOST_AUTO_TEST_CASE( parse_accepts_nesting_up_to_the_limit ) {
    const size_t maxDepth = skutils::json_limits::MAX_NESTING_DEPTH;
    BOOST_CHECK( !parseError( nested( 1 ) ) );
    BOOST_CHECK( !parseError( nested( maxDepth ) ) );
    BOOST_CHECK( parseError( nested( maxDepth + 1 ) ) == boost::json::error::too_deep );
    BOOST_CHECK( parseError( nested( 100000 ) ) == boost::json::error::too_deep );
    BOOST_CHECK( parseError( std::string( 100000, '[' ) ) == boost::json::error::too_deep );

    // objects count as levels too
    const std::string head = R"({"jsonrpc":"2.0","id":1,"method":"m","params":)";
    BOOST_CHECK( !parseError( head + nested( maxDepth - 1 ) + "}" ) );
    BOOST_CHECK( parseError( head + nested( maxDepth ) + "}" ) == boost::json::error::too_deep );
    std::string objects;
    for ( size_t i = 0; i < maxDepth + 1; ++i )
        objects += R"({"a":)";
    BOOST_CHECK( parseError( objects ) == boost::json::error::too_deep );

    // brackets inside strings are data, many siblings are not depth
    BOOST_CHECK( !parseError( "[\"" + std::string( 1000, '[' ) + "\"]" ) );
    std::string siblings = "[";
    for ( size_t i = 0; i < 1000; ++i )
        siblings += "[],";
    BOOST_CHECK( !parseError( siblings + "{}]" ) );
}

BOOST_AUTO_TEST_CASE( parse_is_strict ) {
    const std::vector< std::string > malformed = { "", " ", "{", "[1,]", "{'a':1}", "{\"a\":1} x",
        "{}{}", "nul", "NaN", "[Infinity]", "[1] // comment", "[/* comment */]", "\"\xff\"",
        "\"\\ud83d\"", "\"a\tb\"", "[01]", "{\"a\"}", "x" + nested( 100 ) };
    for ( const std::string& text : malformed ) {
        const boost::system::error_code ec = parseError( text );
        BOOST_CHECK_MESSAGE( ec, text );
        BOOST_CHECK_MESSAGE( ec != boost::json::error::too_deep, text );
    }
    for ( const char* text : { "1", "\"s\"", "null", "true", " \n\t[ 1 , 2 ] \r\n", "{}" } )
        BOOST_CHECK_MESSAGE( !parseError( text ), text );
}

BOOST_AUTO_TEST_CASE( parse_skips_leading_byte_order_mark ) {
    const std::string bom = "\xEF\xBB\xBF";
    BOOST_CHECK( parsed( bom + R"({"id":7})" ) == parsed( R"({"id":7})" ) );
    BOOST_CHECK( parseError( bom ) );
    BOOST_CHECK( parseError( bom + bom + "1" ) );
    BOOST_CHECK( parseError( "[" + bom + "1]" ) );
    BOOST_CHECK( parseError( "\xEF\xBB[1]" ) );
}

BOOST_AUTO_TEST_CASE( parse_keeps_values ) {
    const boost::json::value value = parsed(
        R"([-9223372036854775808,9223372036854775807,18446744073709551615,0.1,1e2,)"
        R"(18446744073709551616,1E400,"\u0041\u00e9\ud83d\ude00\/\n",{"a":1,"a":2}])" );
    const boost::json::array& items = value.as_array();
    BOOST_CHECK_EQUAL( items[0].as_int64(), std::numeric_limits< int64_t >::min() );
    BOOST_CHECK_EQUAL( items[1].as_int64(), std::numeric_limits< int64_t >::max() );
    BOOST_CHECK_EQUAL( items[2].as_uint64(), std::numeric_limits< uint64_t >::max() );
    BOOST_CHECK_EQUAL( items[3].as_double(), 0.1 );
    BOOST_CHECK_EQUAL( items[4].as_double(), 100.0 );
    BOOST_CHECK_EQUAL( items[5].as_double(), 18446744073709551616.0 );
    BOOST_CHECK( std::isinf( items[6].as_double() ) );
    BOOST_CHECK_EQUAL( std::string( items[7].as_string().c_str() ), "A\xC3\xA9\xF0\x9F\x98\x80/\n" );
    // the last of duplicate keys wins
    BOOST_CHECK_EQUAL( items[8].as_object().size(), size_t( 1 ) );
    BOOST_CHECK_EQUAL( items[8].at( "a" ).as_int64(), 2 );

    // what was parsed is written back as it was, members in their order
    const std::string request =
        R"({"jsonrpc":"2.0","method":"eth_call","params":[{"to":"0x01","data":"0x"},"latest"],)"
        R"("id":"\u043f\"\\"})";
    BOOST_CHECK( parsed( boost::json::serialize( parsed( request ) ) ) == parsed( request ) );
    BOOST_CHECK_EQUAL( boost::json::serialize( parsed( R"( { "b" : 1 , "a" : [ ] } )" ) ),
        R"({"b":1,"a":[]})" );
}

BOOST_AUTO_TEST_CASE( parse_builds_in_the_given_storage ) {
    unsigned char buffer[1024];
    boost::json::monotonic_resource resource( buffer, sizeof( buffer ) );
    boost::system::error_code ec;
    const boost::json::value inBuffer =
        skutils::json_rpc::parse( R"({"id":[1,"a"]})", ec, &resource );
    BOOST_REQUIRE( !ec );
    BOOST_CHECK( inBuffer.storage().get() == &resource );
    BOOST_CHECK( inBuffer.at( "id" ).storage().get() == &resource );

    const boost::json::value shared = skutils::json_rpc::parse( "[[]]", ec,
        boost::json::make_shared_resource< boost::json::monotonic_resource >() );
    BOOST_REQUIRE( !ec );
    BOOST_CHECK( shared.storage().is_shared() );

    // a failed parse gives null
    BOOST_CHECK( skutils::json_rpc::parse( "[", ec, &resource ).is_null() );
    BOOST_CHECK( ec );
}

BOOST_AUTO_TEST_CASE( method_of_call ) {
    BOOST_CHECK_EQUAL( method_of( parsed( R"({"method":"eth_call","id":1})" ) ), "eth_call" );
    BOOST_CHECK_EQUAL( method_of( parsed( R"({"method":"eth_\u0063all"})" ) ), "eth_call" );
    for ( const char* notNamed : { R"({"id":1})", R"({"method":5})", R"({"method":null})",
              R"({"method":["eth_call"]})", R"({"method":""})", R"(["method"])", "\"method\"",
              "1", "null" } )
        BOOST_CHECK_MESSAGE( method_of( parsed( notNamed ) ).empty(), notNamed );
}

BOOST_AUTO_TEST_CASE( id_of_call ) {
    for ( const char* id : { "1", "-5", "18446744073709551615", "1.5", "\"abc\"", "\"\"", "null",
              "true", "[1]", R"({"a":1})" } ) {
        const boost::json::value call =
            parsed( std::string( R"({"method":"m","id":)" ) + id + "}" );
        const boost::json::value* found = id_of( call );
        BOOST_REQUIRE_MESSAGE( found, id );
        BOOST_CHECK_MESSAGE( *found == parsed( id ), id );
    }
    for ( const char* withoutId :
        { R"({"method":"m"})", "{}", R"(["id"])", "\"id\"", "7", "null",
            // a number that cannot be written back as a JSON number
            R"({"id":1E400})", R"({"id":-1E400})" } )
        BOOST_CHECK_MESSAGE( !id_of( parsed( withoutId ) ), withoutId );
}

BOOST_AUTO_TEST_CASE( error_answer_is_a_json_rpc_error ) {
    const boost::json::value answer =
        parsed( error_answer( parsed( R"({"k":[1,"v"]})" ), -32000, "bad \"thing\"\n\xD0\xBF" ) );
    BOOST_CHECK_EQUAL( answer.as_object().size(), size_t( 3 ) );
    BOOST_CHECK_EQUAL( answer.at( "jsonrpc" ).as_string(), "2.0" );
    BOOST_CHECK( answer.at( "id" ) == parsed( R"({"k":[1,"v"]})" ) );
    BOOST_CHECK_EQUAL( answer.at( "error" ).as_object().size(), size_t( 2 ) );
    BOOST_CHECK_EQUAL( answer.at( "error" ).at( "code" ).as_int64(), -32000 );
    BOOST_CHECK_EQUAL(
        answer.at( "error" ).at( "message" ).as_string(), "bad \"thing\"\n\xD0\xBF" );

    BOOST_CHECK_EQUAL( error_answer( nullptr, -32600, "" ),
        R"({"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":""}})" );
    BOOST_CHECK_EQUAL( error_answer( "7", 1, "m" ),
        R"({"jsonrpc":"2.0","id":"7","error":{"code":1,"message":"m"}})" );
}

BOOST_AUTO_TEST_CASE( answer_from_error_text_takes_id_of_request ) {
    using skutils::http_pg::server_side_request_handler;
    auto answerTo = []( const char* description, const char* request ) {
        return parsed(
            server_side_request_handler::answer_from_error_text( description, parsed( request ) ) );
    };
    boost::json::value answer = answerTo( "it failed", R"({"id":{"a":1},"method":"m"})" );
    BOOST_CHECK_EQUAL( answer.as_object().size(), size_t( 2 ) );
    BOOST_CHECK_EQUAL( answer.at( "error" ).as_string(), "it failed" );
    BOOST_CHECK( answer.at( "id" ) == parsed( R"({"a":1})" ) );
    BOOST_CHECK( answerTo( "e", R"({"id":null})" ).at( "id" ).is_null() );

    for ( const char* withoutId :
        { R"({"method":"m"})", R"([{"id":1}])", "5", "null", R"({"id":1E400})" } )
        BOOST_CHECK_EQUAL( answerTo( "e", withoutId ).at( "id" ).as_string(), "0xBADF00D" );

    BOOST_CHECK_EQUAL( answerTo( "", "{}" ).at( "error" ).as_string(), "unknown error" );
    BOOST_CHECK_EQUAL( answerTo( nullptr, "{}" ).at( "error" ).as_string(), "unknown error" );
    // only ASCII gets into the text
    BOOST_CHECK_EQUAL( answerTo( "a\xD0\xBF\"b", "{}" ).at( "error" ).as_string(), "a??\"b" );
}

BOOST_AUTO_TEST_CASE( http_server_parses_once_and_sends_the_answer_as_is ) {
    PgServerFixture fixture;
    const std::string storedAnswer = R"(  {"result" : "kept as is \u0041"}  )";
    fixture.handler = [&]( const boost::json::value&, const std::string&, int, const std::string&,
                          int ) {
        skutils::result_of_http_request result;
        result.strOut_ = storedAnswer;
        return result;
    };

    const std::string request =
        R"({"jsonrpc":"2.0","id":1,"method":"m","params":[1.5,{"a":null}]})";
    BOOST_CHECK_EQUAL( fixture.post( " \n" + request + "\t" ), storedAnswer );
    BOOST_CHECK_EQUAL( fixture.callCount.load(), size_t( 1 ) );
    BOOST_CHECK( parsed( fixture.lastRequest ) == parsed( request ) );
    BOOST_CHECK_EQUAL( fixture.lastOrigin.rfind( "http://127.0.0.1:", 0 ), 0 );

    // a batch, and values that are not requests, get to the handler as they are
    const std::vector< std::string > notSingleCalls = { "[" + request + "," + request + "]", "[]",
        "7", "null", "\"s\"" };
    for ( const std::string& body : notSingleCalls ) {
        BOOST_CHECK_EQUAL( fixture.post( body ), storedAnswer );
        BOOST_CHECK( parsed( fixture.lastRequest ) == parsed( body ) );
    }
    BOOST_CHECK_EQUAL( fixture.callCount.load(), size_t( 6 ) );

    // a request bigger than the buffer on the stack of the server
    const std::string bigRequest =
        R"({"jsonrpc":"2.0","id":1,"method":"m","params":[")" + std::string( 100000, 'a' ) + "\"]}";
    BOOST_CHECK_EQUAL( fixture.post( bigRequest ), storedAnswer );
    BOOST_CHECK_EQUAL( fixture.lastRequest, bigRequest );

    fixture.handler = []( const boost::json::value&, const std::string&, int, const std::string&,
                          int ) {
        skutils::result_of_http_request result;
        result.isBinary_ = true;
        result.vecBytes_ = { 'b', 'i', 'n', 0x01, 0xff };
        result.strOut_ = "not sent";
        return result;
    };
    BOOST_CHECK_EQUAL( fixture.post( request ), std::string( "bin\x01\xff" ) );
}

BOOST_AUTO_TEST_CASE( http_server_answers_bad_requests_itself ) {
    PgServerFixture fixture;
    fixture.handler = []( const boost::json::value&, const std::string&, int, const std::string&,
                          int ) -> skutils::result_of_http_request {
        BOOST_FAIL( "the handler must not get a request that is not JSON" );
        return {};
    };

    for ( const char* body : { "", "{", R"({"id":5,"method":"m",})", "{} {}", "\"\xff\"" } ) {
        const boost::json::value answer = parsed( fixture.post( body ) );
        BOOST_CHECK_MESSAGE(
            answer.at( "error" ).as_string().starts_with( "JSON parse error: " ), body );
        BOOST_CHECK_EQUAL( answer.at( "id" ).as_string(), "0xBADF00D" );
    }

    bool isHttpError = false;
    const std::vector< std::string > tooDeep = { nested( skutils::json_limits::MAX_NESTING_DEPTH + 1 ),
        R"({"id":5,"method":"m","params":)" + nested( 100000 ) + "}" };
    for ( const std::string& body : tooDeep ) {
        const boost::json::value answer = parsed( fixture.post( body, isHttpError ) );
        BOOST_CHECK( isHttpError );
        BOOST_CHECK( answer.at( "id" ).is_null() );
        BOOST_CHECK_EQUAL( answer.at( "error" ).at( "code" ).as_int64(), -32600 );
        BOOST_CHECK_EQUAL( answer.at( "error" ).at( "message" ).as_string(),
            "JSON is nested deeper than 64 levels" );
    }
    BOOST_CHECK_EQUAL( fixture.callCount.load(), size_t( 0 ) );
}

BOOST_AUTO_TEST_CASE( http_server_answers_for_a_handler_that_throws ) {
    PgServerFixture fixture;
    fixture.handler = []( const boost::json::value& request, const std::string&, int,
                          const std::string&, int ) -> skutils::result_of_http_request {
        if ( method_of( request ) == "unknown" )
            throw 5;
        throw std::runtime_error( "handler said \"no\"" );
    };

    boost::json::value answer = parsed( fixture.post( R"({"id":"q","method":"m"})" ) );
    BOOST_CHECK_EQUAL( answer.at( "error" ).as_string(), "handler said \"no\"" );
    BOOST_CHECK_EQUAL( answer.at( "id" ).as_string(), "q" );

    answer = parsed( fixture.post( R"([{"id":"q","method":"m"}])" ) );
    BOOST_CHECK_EQUAL( answer.at( "error" ).as_string(), "handler said \"no\"" );
    BOOST_CHECK_EQUAL( answer.at( "id" ).as_string(), "0xBADF00D" );

    answer = parsed( fixture.post( R"({"id":3,"method":"unknown"})" ) );
    BOOST_CHECK_EQUAL( answer.at( "error" ).as_string(), "unknown exception in HTTP handler" );
    BOOST_CHECK_EQUAL( answer.at( "id" ).as_int64(), 3 );
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
