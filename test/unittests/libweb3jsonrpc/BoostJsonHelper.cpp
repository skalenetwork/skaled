#include <libethcore/CommonJS.h>
#include <libethereum/TransactionReceipt.h>
#include <libweb3jsonrpc/JsonHelper.h>

#include <boost/test/unit_test.hpp>

#include <sstream>
#include <string>
#include <vector>

// The Boost.JSON forms that the fast JSON RPC handlers read requests from and answer with

using namespace dev;
using namespace dev::eth;

namespace {

const Address c_address( "0x1111111111111111111111111111111111111111" );
const Address c_otherAddress( "0x2222222222222222222222222222222222222222" );
const h256 c_topic( "0x" + std::string( 64, 'a' ) );
const h256 c_otherTopic( "0x" + std::string( 64, 'b' ) );
const h256 c_blockHash( "0x" + std::string( 64, 'c' ) );
const h256 c_transactionHash( "0x" + std::string( 64, 'd' ) );

boost::json::value parsed( std::string_view text ) {
    return boost::json::parse( text );
}

// how the jsoncpp server reads what a fast handler wrote
Json::Value asJsonCpp( const boost::json::value& value ) {
    Json::Value result;
    std::istringstream( boost::json::serialize( value ) ) >> result;
    return result;
}

bool isInvalidParams( const jsonrpc::JsonRpcException& ex ) {
    return ex.GetCode() == jsonrpc::Errors::ERROR_RPC_INVALID_PARAMS;
}

std::string quoted( const std::string& text ) {
    return "\"" + text + "\"";
}

LocalisedLogEntries someLogs() {
    const LogEntry entry( c_address, { c_topic, c_otherTopic }, bytes{ 1, 2, 3 } );
    const LogEntry bare( c_otherAddress, {}, bytes() );
    return {
        LocalisedLogEntry( entry, c_blockHash, 7, c_transactionHash, 3, 5, BlockPolarity::Live ),
        LocalisedLogEntry( bare, c_blockHash, 0, c_transactionHash, 0, 0, BlockPolarity::Dead ),
        LocalisedLogEntry( entry ),  // not mined
        LocalisedLogEntry( entry, c_topic ),  // special
    };
}

}  // namespace

BOOST_AUTO_TEST_SUITE( BoostJsonHelperSuite )

BOOST_AUTO_TEST_CASE( log_entries_are_written_as_by_jsoncpp ) {
    const LocalisedLogEntries logs = someLogs();
    for ( const LocalisedLogEntry& log : logs )
        BOOST_CHECK_EQUAL( asJsonCpp( toBoostJson( log, {} ) ), toJson( log ) );
    BOOST_CHECK_EQUAL( asJsonCpp( dev::toBoostJson( logs, {} ) ), dev::toJson( logs ) );
    BOOST_CHECK( dev::toBoostJson( LocalisedLogEntries(), {} ).empty() );

    const boost::json::value mined = toBoostJson( logs[0], {} );
    BOOST_CHECK( mined == parsed( R"({"data":"0x010203","address":)" + quoted( toJS( c_address ) ) +
                                  R"(,"topics":[)" + quoted( toJS( c_topic ) ) + "," +
                                  quoted( toJS( c_otherTopic ) ) +
                                  R"(],"polarity":true,"type":"mined","blockNumber":"0x7",)"
                                  R"("blockHash":)" +
                                  quoted( toJS( c_blockHash ) ) +
                                  R"(,"logIndex":"0x5","transactionHash":)" +
                                  quoted( toJS( c_transactionHash ) ) +
                                  R"(,"transactionIndex":"0x3"})" ) );

    const boost::json::value pending = toBoostJson( logs[2], {} );
    BOOST_CHECK_EQUAL( pending.at( "type" ).as_string(), "pending" );
    BOOST_CHECK( !pending.at( "polarity" ).as_bool() );
    for ( const char* name :
        { "blockNumber", "blockHash", "logIndex", "transactionHash", "transactionIndex" } )
        BOOST_CHECK( pending.at( name ).is_null() );

    BOOST_CHECK( toBoostJson( logs[3], {} ) == boost::json::value( toJS( c_topic ) ) );

    // everything is built in the storage of the answer
    boost::json::monotonic_resource resource;
    const boost::json::array inResource = dev::toBoostJson( logs, &resource );
    BOOST_CHECK( inResource.storage().get() == &resource );
    BOOST_CHECK( inResource[0].at( "topics" ).storage().get() == &resource );
    BOOST_CHECK( inResource[3].storage().get() == &resource );
}

BOOST_AUTO_TEST_CASE( receipts_are_written_as_by_jsoncpp ) {
    const LogEntries logs = { LogEntry( c_address, { c_topic }, bytes{ 0xff } ),
        LogEntry( c_otherAddress, {}, bytes() ) };

    const LocalisedTransactionReceipt deployment(
        TransactionReceipt( uint8_t( 1 ), 21000, logs, "it was reverted" ), c_transactionHash,
        c_blockHash, 9, 4, c_address, Address(), 20000, c_otherAddress, 2, 1000 );
    const boost::json::object written = toBoostJson( deployment, {} );
    BOOST_CHECK_EQUAL( asJsonCpp( written ), toJson( deployment ) );
    BOOST_CHECK_EQUAL( written.at( "status" ).as_string(), "0x1" );
    BOOST_CHECK_EQUAL( written.at( "contractAddress" ).as_string(), toJS( c_otherAddress ) );
    BOOST_CHECK_EQUAL( written.at( "revertReason" ).as_string(), "it was reverted" );
    BOOST_CHECK_EQUAL( written.at( "type" ).as_string(), "0x2" );
    BOOST_CHECK_EQUAL( written.at( "effectiveGasPrice" ).as_string(), "0x3e8" );
    BOOST_CHECK_EQUAL( written.at( "logs" ).as_array().size(), size_t( 2 ) );
    BOOST_CHECK_EQUAL( written.at( "logs" ).at( 1 ).at( "logIndex" ).as_string(), "0x1" );
    BOOST_CHECK( !written.contains( "stateRoot" ) );

    const LocalisedTransactionReceipt call( TransactionReceipt( c_blockHash, 21000, {} ),
        c_transactionHash, c_blockHash, 9, 0, c_address, c_otherAddress, 21000 );
    const boost::json::object writtenCall = toBoostJson( call, {} );
    BOOST_CHECK_EQUAL( asJsonCpp( writtenCall ), toJson( call ) );
    BOOST_CHECK( writtenCall.at( "contractAddress" ).is_null() );
    BOOST_CHECK_EQUAL( writtenCall.at( "stateRoot" ).as_string(), toJS( c_blockHash ) );
    BOOST_CHECK( writtenCall.at( "logs" ).as_array().empty() );
    BOOST_CHECK( !writtenCall.contains( "status" ) );
    BOOST_CHECK( !writtenCall.contains( "revertReason" ) );

    boost::json::monotonic_resource resource;
    const boost::json::object inResource = toBoostJson( deployment, &resource );
    BOOST_CHECK( inResource.storage().get() == &resource );
    BOOST_CHECK( inResource.at( "logs" ).at( 0 ).storage().get() == &resource );
}

BOOST_AUTO_TEST_CASE( block_parameter_of_eip_1898 ) {
    const std::string hash = quoted( toJS( c_blockHash ) );
    BOOST_CHECK_EQUAL( getBlockFromEIP1898Json( parsed( R"("latest")" ) ), "latest" );
    BOOST_CHECK_EQUAL( getBlockFromEIP1898Json( parsed( R"("0x5")" ) ), "0x5" );
    BOOST_CHECK_EQUAL( getBlockFromEIP1898Json( parsed( R"("")" ) ), "" );

    const std::vector< std::string > valid = { R"({"blockNumber":"0x1"})",
        R"({"blockHash":)" + hash + "}", R"({"blockHash":)" + hash + R"(,"requireCanonical":true})",
        R"({"requireCanonical":false,"blockHash":)" + hash + "}" };
    for ( const std::string& block : valid ) {
        BOOST_CHECK_MESSAGE( validateEIP1898Json( parsed( block ) ), block );
        BOOST_CHECK_EQUAL( getBlockFromEIP1898Json( parsed( block ) ), "latest" );
    }

    const std::vector< std::string > invalid = { "5", "null", "true", "[]", R"(["latest"])", "{}",
        R"({"blockNumber":1})", R"({"blockNumber":null})", R"({"blockNumber":"0x1","x":1})",
        R"({"blockHash":1})", R"({"blockHash":)" + hash + R"(,"x":1})",
        R"({"blockHash":)" + hash + R"(,"requireCanonical":"yes"})",
        R"({"blockHash":)" + hash + R"(,"requireCanonical":true,"x":1})",
        R"({"requireCanonical":true})", R"({"blockHash":)" + hash + R"(,"blockNumber":"0x1"})" };
    for ( const std::string& block : invalid ) {
        BOOST_CHECK_MESSAGE( !validateEIP1898Json( parsed( block ) ), block );
        BOOST_CHECK_EXCEPTION( getBlockFromEIP1898Json( parsed( block ) ),
            jsonrpc::JsonRpcException, isInvalidParams );
    }
}

BOOST_AUTO_TEST_CASE( transaction_skeleton_is_read_as_from_jsoncpp ) {
    const std::string from = quoted( toJS( c_address ) );
    const std::string to = quoted( toJS( c_otherAddress ) );
    const std::string full = R"({"from":)" + from + R"(,"to":)" + to +
                             R"(,"value":"0x10","gas":"0x5208","gasPrice":"0x7",)"
                             R"("maxFeePerGas":"0x9","data":"0x0102","nonce":"0x3","other":5})";
    TransactionSkeleton skeleton = boostJsonToTransactionSkeleton( parsed( full ) );
    BOOST_CHECK( !skeleton.creation );
    BOOST_CHECK_EQUAL( skeleton.from, c_address );
    BOOST_CHECK_EQUAL( skeleton.to, c_otherAddress );
    BOOST_CHECK_EQUAL( skeleton.value, 16 );
    BOOST_CHECK_EQUAL( skeleton.gas, 21000 );
    BOOST_CHECK_EQUAL( skeleton.gasPrice, 7 );
    BOOST_CHECK( skeleton.data == bytes( { 1, 2 } ) );
    BOOST_CHECK_EQUAL( skeleton.nonce, 3 );
    BOOST_CHECK_EQUAL( toJson( skeleton ), toJson( toTransactionSkeleton( asJsonCpp( parsed( full ) ) ) ) );

    skeleton = boostJsonToTransactionSkeleton( parsed( R"({"to":)" + to + R"(,"maxFeePerGas":"0x9"})" ) );
    BOOST_CHECK( !skeleton.creation );
    BOOST_CHECK_EQUAL( skeleton.from, Address() );
    BOOST_CHECK_EQUAL( skeleton.value, 0 );
    BOOST_CHECK_EQUAL( skeleton.gasPrice, 9 );
    BOOST_CHECK_EQUAL( skeleton.gas, Invalid256 );
    BOOST_CHECK_EQUAL( skeleton.nonce, Invalid256 );
    BOOST_CHECK( skeleton.data.empty() );

    for ( const char* creation : { "{}", R"({"to":""})", R"({"to":"0x"})", R"({"data":"0x00"})" } ) {
        skeleton = boostJsonToTransactionSkeleton( parsed( creation ) );
        BOOST_CHECK_MESSAGE( skeleton.creation, creation );
        BOOST_CHECK_EQUAL( skeleton.to, Address() );
    }

    // the last of "code", "data" and "input" that is given is the data
    auto dataOf = []( const char* text ) {
        return boostJsonToTransactionSkeleton( parsed( text ) ).data;
    };
    BOOST_CHECK( dataOf( R"({"code":"0x01"})" ) == bytes{ 1 } );
    BOOST_CHECK( dataOf( R"({"data":"0x02","code":"0x01"})" ) == bytes{ 2 } );
    BOOST_CHECK( dataOf( R"({"input":"0x03","data":"0x02","code":"0x01"})" ) == bytes{ 3 } );
    BOOST_CHECK( dataOf( R"({"input":"0x","data":"0x02"})" ).empty() );

    // what is not an object describes nothing
    for ( const char* notObject : { "\"0x00\"", "5", "null", "[]", R"([{"to":"0x"}])" } ) {
        skeleton = boostJsonToTransactionSkeleton( parsed( notObject ) );
        BOOST_CHECK_MESSAGE( !skeleton.creation, notObject );
        BOOST_CHECK_EQUAL( skeleton.gas, Invalid256 );
    }

    for ( const char* name : { "from", "to", "value", "gas", "gasPrice", "maxFeePerGas", "code",
              "data", "input", "nonce" } )
        for ( const char* notString : { "5", "null", "true", "[\"0x01\"]", "{}" } ) {
            const std::string text = "{" + quoted( name ) + ":" + notString + "}";
            BOOST_CHECK_EXCEPTION( boostJsonToTransactionSkeleton( parsed( text ) ),
                jsonrpc::JsonRpcException, isInvalidParams );
        }
    // "maxFeePerGas" is not looked at when "gasPrice" is given
    BOOST_CHECK_EQUAL( boostJsonToTransactionSkeleton(
                           parsed( R"({"gasPrice":"0x7","maxFeePerGas":5})" ) )
                           .gasPrice,
        7 );

    for ( const char* malformed : { R"({"data":"0xzz"})", R"({"from":"0x12"})", R"({"to":"zz"})",
              R"({"gas":"lots"})" } )
        BOOST_CHECK_THROW( boostJsonToTransactionSkeleton( parsed( malformed ) ), std::exception );
}

BOOST_AUTO_TEST_CASE( log_filter_is_read ) {
    const std::string address = quoted( toJS( c_address ) );
    const std::string otherAddress = quoted( toJS( c_otherAddress ) );
    const std::string topic = quoted( toJS( c_topic ) );
    const std::string otherTopic = quoted( toJS( c_otherTopic ) );
    auto filterOf = []( const std::string& text ) { return boostJsonToLogFilter( parsed( text ) ); };

    LogFilter expected( 1, LatestBlock );
    expected.address( c_address );
    expected.topic( 0, c_topic );
    expected.topic( 1, c_topic );
    expected.topic( 1, c_otherTopic );
    expected.topic( 3, c_otherTopic );
    BOOST_CHECK_EQUAL( filterOf( R"({"fromBlock":"0x1","toBlock":"latest","address":)" + address +
                                 R"(,"topics":[)" + topic + ",[" + topic + ",null," + otherTopic +
                                 "],null,[" + otherTopic + R"(]],"other":1})" )
                           .sha3(),
        expected.sha3() );

    expected = LogFilter( 0, PendingBlock );
    expected.address( c_address );
    expected.address( c_otherAddress );
    BOOST_CHECK_EQUAL( filterOf( R"({"fromBlock":"earliest","toBlock":"pending","address":[)" +
                                 address + ",5,null,[" + address + "]," + otherAddress + "]}" )
                           .sha3(),
        expected.sha3() );

    // block numbers given as JSON numbers
    BOOST_CHECK_EQUAL( filterOf( R"({"fromBlock":1,"toBlock":3})" ).sha3(), LogFilter( 1, 3 ).sha3() );
    BOOST_CHECK_EQUAL( filterOf( R"({"fromBlock":2147483647})" ).earliest(), 2147483647u );
    BOOST_CHECK_EQUAL( filterOf( R"({"toBlock":-1})" ).latest(), static_cast< BlockNumber >( -1 ) );

    // what cannot be a part of a filter is skipped
    const h256 unfiltered = LogFilter().sha3();
    const std::vector< std::string > skipped = { "{}", "5", "null", "[]", "\"latest\"",
        R"({"fromBlock":2147483648,"toBlock":18446744073709551615})",
        R"({"fromBlock":1.0,"toBlock":1e400})", R"({"fromBlock":null,"toBlock":true})",
        R"({"fromBlock":[1],"toBlock":{"a":1}})", R"({"address":5})", R"({"address":null})",
        R"({"address":{"a":)" + address + "}}", R"({"address":[5,null,[]]})",
        R"({"topics":)" + topic + "}", R"({"topics":{"0":)" + topic + "}}",
        R"({"topics":[5,null,true,{},[5,null,[)" + topic + "]]]}",
        // only four positions hold topics
        R"({"topics":[null,null,null,null,)" + topic + "]}" };
    for ( const std::string& text : skipped )
        BOOST_CHECK_MESSAGE( filterOf( text ).sha3() == unfiltered, text );

    for ( const char* malformed : { R"({"fromBlock":"nonsense"})", R"({"address":"0xzz"})",
              R"({"address":["0x12"]})", R"({"topics":["0xzz"]})" } )
        BOOST_CHECK_THROW( filterOf( malformed ), std::exception );
}

BOOST_AUTO_TEST_SUITE_END()
