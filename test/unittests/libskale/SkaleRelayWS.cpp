#include "../libskutils/RawWsClient.h"
#include "../libskutils/test_skutils_helper.h"

#include <libdevcore/TransientDirectory.h>
#include <libethereum/BlockChain.h>
#include <libethereum/ChainParams.h>
#include <libskale/httpserveroverride.h>
#include <skutils/json_limits.h>
#include <test/tools/libtestutils/FixedClient.h>

#include <boost/log/utility/setup/console.hpp>
#include <boost/test/unit_test.hpp>

#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

using nlohmann::json;
using skutils::test::RawWsClient;
using std::string;

namespace {

const string c_request = R"({"jsonrpc":"2.0","id":7,"method":"eth_test"})";

// Gives every JSON-RPC request the same answer
struct FixedAnswerHandler : public jsonrpc::IClientConnectionHandler {
    string answer = R"({"jsonrpc":"2.0","id":7,"result":"ok"})";
    void HandleRequest( const string& /*request*/, string& result ) override { result = answer; }
};

// Throws on one message and handles the others as usual
struct FaultyPeer : public SkaleWsPeer {
    using SkaleWsPeer::SkaleWsPeer;
    void onMessage( const string& msg, skutils::ws::opcv eOpCode ) override {
        if ( msg == "fail" )
            throw std::runtime_error( "test failure" );
        SkaleWsPeer::onMessage( msg, eOpCode );
    }
};

class LogCapture {
    std::ostringstream stream;
    decltype( boost::log::add_console_log( stream ) ) sink = boost::log::add_console_log( stream );

public:
    ~LogCapture() { boost::log::core::get()->remove_sink( sink ); }
    bool contains( const string& text ) {
        auto lock = sink->locked_backend();
        return stream.str().find( text ) != string::npos;
    }
};

struct SkaleRelayWSFixture {
    const int port = skutils::test::g_nDefaultPort + 310;
    const std::shared_ptr< dev::eth::ChainParams > chainParams =
        std::make_shared< dev::eth::ChainParams >();
    dev::TransientDirectory dataDir;
    dev::eth::BlockChain blockChain{ chainParams, dataDir.path() };
    dev::test::FixedClient ethClient{ blockChain, dev::eth::Block( dev::eth::Block::Null ) };
    FixedAnswerHandler handler;
    SkaleServerOverride server{ chainParams, &ethClient, SkaleServerOverride::opts_t() };
    SkaleRelayWS relay{ 4, "127.0.0.1", "ws", port, e_server_mode_t::esm_standard };

    SkaleRelayWSFixture() { server.SetHandler( &handler ); }
    ~SkaleRelayWSFixture() {
        relay.stop();
        relay.close();
    }

    json ask( RawWsClient& client, const string& request ) {
        string answer;
        BOOST_REQUIRE( client.sendText( request ) );
        BOOST_REQUIRE_MESSAGE( client.readMessage( answer ), "no answer to " << request );
        return json::parse( answer );
    }

    void requireServing( RawWsClient& connected ) {
        BOOST_REQUIRE_EQUAL( ask( connected, c_request )["result"].get< string >(), "ok" );
        RawWsClient newcomer( port );
        BOOST_REQUIRE_EQUAL( ask( newcomer, c_request )["result"].get< string >(), "ok" );
    }
};

}  // namespace

BOOST_AUTO_TEST_SUITE( JsonRpcSuite )
BOOST_FIXTURE_TEST_SUITE( SkaleRelayWSSuite, SkaleRelayWSFixture )

BOOST_AUTO_TEST_CASE( request_with_invalid_utf8_gets_an_error ) {
    BOOST_REQUIRE( relay.start( &server ) );
    RawWsClient bystander( port );

    // a request, and how the error message shows it
    const std::pair< string, string > cases[] = {
        { "{\"id\":7,\"\xff\xfe\":\"eth_test\"}",
            "{\"id\":7,\"\xef\xbf\xbd\xef\xbf\xbd\":\"eth_test\"}" },
        { "{\"id\":7,\"method\":\"eth_test\",\"pad\":\"caf\xe9\"}",
            "{\"id\":7,\"method\":\"eth_test\",\"pad\":\"caf\xef\xbf\xbd\"}" },
        // valid text of a bad request stays as it is
        { "{\"id\":7,\"pad\":\"caf\xc3\xa9\"}", "{\"id\":7,\"pad\":\"caf\xc3\xa9\"}" },
    };
    for ( const auto& [request, shown] : cases ) {
        RawWsClient client( port );
        const json error = ask( client, request )["error"];
        BOOST_CHECK_EQUAL( error["code"].get< int >(), -32000 );
        BOOST_CHECK_EQUAL( error["message"].get< string >(), "Bad JSON RPC request: " + shown );
        requireServing( bystander );
    }
}

// for example the revert reason of a contract, which can be any bytes
BOOST_AUTO_TEST_CASE( answer_with_invalid_utf8_becomes_an_error ) {
    handler.answer =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"error\":{\"code\":3,\"message\":\"caf\xe9\"}}";
    BOOST_REQUIRE( relay.start( &server ) );
    RawWsClient client( port );

    const json answer = ask( client, c_request );
    BOOST_CHECK_EQUAL( answer["id"].get< int >(), 7 );
    BOOST_CHECK_EQUAL( answer["error"]["code"].get< int >(), -32000 );

    const json batchAnswer = ask( client, "[" + c_request + "," + c_request + "]" );
    BOOST_REQUIRE_EQUAL( batchAnswer.size(), 2 );
    for ( const json& part : batchAnswer )
        BOOST_CHECK_EQUAL( part["error"]["code"].get< int >(), -32000 );
}

BOOST_AUTO_TEST_CASE( deeply_nested_json_is_rejected ) {
    const size_t maxDepth = skutils::json_limits::MAX_NESTING_DEPTH;
    auto nested = []( size_t depth ) { return string( depth, '[' ) + string( depth, ']' ); };
    BOOST_REQUIRE( relay.start( &server ) );
    RawWsClient client( port );

    // as a batch, and inside the parameters of a single request
    const string tooDeepRequests[] = { nested( maxDepth + 1 ), nested( 100000 ),
        R"({"jsonrpc":"2.0","id":7,"method":"eth_test","params":)" + nested( 100000 ) + "}" };
    for ( const string& request : tooDeepRequests ) {
        const json answer = ask( client, request );
        BOOST_CHECK( answer.at( "id" ).is_null() );
        BOOST_CHECK_EQUAL( answer.at( "error" ).at( "code" ).get< int >(), -32600 );
    }
    // the deepest allowed nesting is refused as any other bad request
    const json error = ask( client, nested( maxDepth ) )["error"];
    BOOST_CHECK_EQUAL( error["code"].get< int >(), -32000 );
    requireServing( client );
}

BOOST_AUTO_TEST_CASE( exception_in_message_handler_closes_only_its_connection ) {
    relay.onPeerInstantiate_ = []( skutils::ws::server& srv,
                                   skutils::ws::hdl_t hdl ) -> skutils::ws::peer_ptr_t {
        return new FaultyPeer( srv, hdl );
    };
    LogCapture log;
    BOOST_REQUIRE( relay.start( &server ) );
    RawWsClient bystander( port );
    RawWsClient client( port );

    BOOST_REQUIRE( client.sendText( "fail" ) );
    int closeStatus = 0;
    BOOST_REQUIRE( client.waitForClose( closeStatus ) );
    BOOST_CHECK_EQUAL( closeStatus, int( skutils::ws::close_status::internal_endpoint_error ) );
    BOOST_CHECK( log.contains( "test failure" ) );
    requireServing( bystander );
}

BOOST_AUTO_TEST_CASE( listener_stopped_by_an_exception_is_logged ) {
    LogCapture log;
    relay.run( []() -> bool { throw std::runtime_error( "test failure" ); } );
    BOOST_CHECK( !relay.isInLoop() );
    BOOST_CHECK( log.contains( "test failure" ) );
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
