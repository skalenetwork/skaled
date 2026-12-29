#include <skutils/json_limits.h>
#include <boost/test/unit_test.hpp>

#include <json.hpp>

#include <algorithm>
#include <functional>
#include <string>

using skutils::json_limits::nesting_depth_exceeds;

BOOST_AUTO_TEST_SUITE( SkUtils )
BOOST_AUTO_TEST_SUITE( json_limits )

static std::string nested( size_t depth, char open, char close ) {
    return std::string( depth, open ) + std::string( depth, close );
}

BOOST_AUTO_TEST_CASE( depth_is_counted_for_arrays_and_objects ) {
    BOOST_REQUIRE( !nesting_depth_exceeds( "", 0 ) );
    BOOST_REQUIRE( !nesting_depth_exceeds( "1", 0 ) );
    BOOST_REQUIRE( nesting_depth_exceeds( "[]", 0 ) );
    BOOST_REQUIRE( !nesting_depth_exceeds( "[]", 1 ) );
    BOOST_REQUIRE( nesting_depth_exceeds( "{}", 0 ) );
    BOOST_REQUIRE( !nesting_depth_exceeds( "{}", 1 ) );

    BOOST_REQUIRE( !nesting_depth_exceeds( nested( 8, '[', ']' ), 8 ) );
    BOOST_REQUIRE( nesting_depth_exceeds( nested( 9, '[', ']' ), 8 ) );

    // depth is the deepest point, not the number of brackets
    BOOST_REQUIRE( !nesting_depth_exceeds( "[[],[],[],[],[],[]]", 2 ) );
    BOOST_REQUIRE( !nesting_depth_exceeds( R"({"a":{"b":[1,2,{"c":3}]},"d":[[4]]})", 4 ) );
    BOOST_REQUIRE( nesting_depth_exceeds( R"({"a":{"b":[1,2,{"c":3}]},"d":[[4]]})", 3 ) );
}

BOOST_AUTO_TEST_CASE( default_limit ) {
    const size_t maxDepth = skutils::json_limits::MAX_NESTING_DEPTH;
    BOOST_REQUIRE( !nesting_depth_exceeds( nested( maxDepth, '[', ']' ) ) );
    BOOST_REQUIRE( nesting_depth_exceeds( nested( maxDepth + 1, '[', ']' ) ) );
    BOOST_REQUIRE( nesting_depth_exceeds( nested( maxDepth + 1, '{', '}' ) ) );
    // unterminated nesting is still counted, it does not have to be valid JSON
    BOOST_REQUIRE( nesting_depth_exceeds( std::string( maxDepth + 1, '[' ) ) );
    BOOST_REQUIRE( nesting_depth_exceeds( std::string( 1000 * 1000, '[' ) ) );
}

BOOST_AUTO_TEST_CASE( brackets_inside_strings_are_not_counted ) {
    const std::string manyBrackets = std::string( 1000, '[' ) + std::string( 1000, '{' );
    BOOST_REQUIRE( !nesting_depth_exceeds( "[\"" + manyBrackets + "\"]", 1 ) );
    // a key is a string as well
    BOOST_REQUIRE( !nesting_depth_exceeds( "{\"" + manyBrackets + "\":1}", 1 ) );
    // an escaped quote does not end the string
    BOOST_REQUIRE( !nesting_depth_exceeds( R"(["\"[[[[", "\\\"[[[["])", 1 ) );
    // an escaped backslash before the closing quote does end it
    BOOST_REQUIRE( nesting_depth_exceeds( R"(["\\",[[[[]]]]])", 4 ) );
    BOOST_REQUIRE( !nesting_depth_exceeds( R"(["\\",[[[[]]]]])", 5 ) );
}

// the answer must agree with what the parser builds
BOOST_AUTO_TEST_CASE( agrees_with_parser ) {
    const std::string samples[] = {
        R"({"jsonrpc":"2.0","id":1,"method":"eth_blockNumber","params":[]})",
        R"([{"jsonrpc":"2.0","id":1,"method":"eth_getLogs","params":[{"topics":[["0x01","0x02"],null]}]}])",
        R"({"a":"]]]]}}}}","b":["\"",{"c":"\\"},[[["\\\""]]]]})",
        R"("just [a] {string}")",
        "\xEF\xBB\xBF[[1]]",  // a byte order mark is accepted by the parser
    };
    for ( const std::string& sample : samples ) {
        nlohmann::json jo = nlohmann::json::parse( sample );
        // depth of the parsed document
        size_t depth = 0;
        std::function< void( const nlohmann::json&, size_t ) > walk =
            [&]( const nlohmann::json& joWalk, size_t level ) {
                if ( !joWalk.is_structured() )
                    return;
                depth = std::max( depth, level + 1 );
                for ( const auto& joChild : joWalk )
                    walk( joChild, level + 1 );
            };
        walk( jo, 0 );
        BOOST_REQUIRE_MESSAGE( !nesting_depth_exceeds( sample, depth ), sample );
        if ( depth > 0 )
            BOOST_REQUIRE_MESSAGE( nesting_depth_exceeds( sample, depth - 1 ), sample );
    }
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
