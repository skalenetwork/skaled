
#include "Debug.h"
#include "JsonHelper.h"


#include <libskale/SkaleDebug.h>

#include <jsonrpccpp/common/exception.h>
#include <libdevcore/CommonIO.h>
#include <libdevcore/CommonJS.h>
#include <libdevcore/JsonUtils.h>
#include <libethcore/CommonJS.h>
#include <libethereum/Client.h>
#include <skutils/eth_utils.h>


#ifdef HISTORIC_STATE

#include <libhistoric/AlethExecutive.h>
#include <libhistoric/AlethStandardTrace.h>
#endif

using namespace std;
using namespace dev;
using namespace dev::rpc;
using namespace dev::eth;
using namespace skale;


Debug::Debug( eth::Client& _eth, SkaleDebugInterface* _debugInterface, const string& argv )
    : m_eth( _eth ), m_debugInterface( _debugInterface ), m_argvOptions( argv ) {}


Json::Value Debug::debug_accountRangeAt( string const&, int, string const&, int ) {
    BOOST_THROW_EXCEPTION( jsonrpc::JsonRpcException( "This API call is not supported" ) );
}

Json::Value Debug::debug_storageRangeAt( string const&, int, string const&, string const&, int ) {
    BOOST_THROW_EXCEPTION( jsonrpc::JsonRpcException( "This API call is not supported" ) );
}

string Debug::debug_preimage( string const& ) {
    BOOST_THROW_EXCEPTION( jsonrpc::JsonRpcException( "This API call is not supported" ) );
}

void Debug::debug_pauseBroadcast( bool _pause ) {
    m_eth.skaleHost()->pauseBroadcast( _pause );
}
void Debug::debug_pauseConsensus( bool _pause ) {
    m_eth.skaleHost()->pauseConsensus( _pause );
}
void Debug::debug_forceBlock() {
    m_eth.skaleHost()->forceEmptyBlock();
}

void Debug::debug_forceBroadcast( const string& _transactionHash ) {
    try {
        h256 h = jsToFixed< 32 >( _transactionHash );
        if ( !m_eth.isKnownTransaction( h ) )
            BOOST_THROW_EXCEPTION(
                jsonrpc::JsonRpcException( jsonrpc::Errors::ERROR_RPC_INVALID_PARAMS ) );

        const Transaction tx = m_eth.transaction( h );
        m_eth.skaleHost()->forcedBroadcast( tx );
    } catch ( ... ) {
        BOOST_THROW_EXCEPTION(
            jsonrpc::JsonRpcException( jsonrpc::Errors::ERROR_RPC_INVALID_PARAMS ) );
    }
}

string Debug::debug_interfaceCall( const string& _arg ) {
    if ( !m_debugInterface ) {
        BOOST_THROW_EXCEPTION( jsonrpc::JsonRpcException( "Debug interface disabled" ) );
    }
    return m_debugInterface->call( _arg );
}

string Debug::debug_getVersion() {
    return Version;
}

string Debug::debug_getArguments() {
    return m_argvOptions;
}

string Debug::debug_getConfig() {
    return redactJsonFields( m_eth.chainParams().getOriginalJson(), c_secretConfigFields );
}

string Debug::debug_getSchainName() {
    return m_eth.chainParams().getSchainName();
}

uint64_t Debug::debug_getSnapshotCalculationTime() {
    return m_eth.getSnapshotCalculationTime();
}

uint64_t Debug::debug_getSnapshotHashCalculationTime() {
    return m_eth.getSnapshotHashCalculationTime();
}

uint64_t Debug::debug_doStateDbCompaction() {
    auto t1 = boost::chrono::high_resolution_clock::now();
    m_eth.doStateDbCompaction();
    auto t2 = boost::chrono::high_resolution_clock::now();

    return boost::chrono::duration_cast< boost::chrono::milliseconds >( t2 - t1 ).count();
}

uint64_t Debug::debug_doBlocksDbCompaction() {
    auto t1 = boost::chrono::high_resolution_clock::now();
    m_eth.doBlocksDbCompaction();
    auto t2 = boost::chrono::high_resolution_clock::now();

    return boost::chrono::duration_cast< boost::chrono::milliseconds >( t2 - t1 ).count();
}

Json::Value Debug::debug_getFutureTransactions() {
    auto res = toJson( m_eth.debugGetFutureTransactions() );
    for ( auto& t : res )
        t.removeMember( "data" );
    return res;
}

Json::Value Debug::debug_getPatchTimestamps() {
    Json::Value jsonResponse;
    const ChainParams& chainParams = m_eth.chainParams();

    size_t numberOfPatches = static_cast< size_t >( SchainPatchEnum::PatchesCount );
    for ( size_t patch = 0; patch < numberOfPatches; patch++ ) {
        SchainPatchEnum patchEnum = static_cast< SchainPatchEnum >( patch );
        std::string patchName = getPatchNameForEnum( patchEnum ) + "Timestamp";
        patchName[0] = tolower( patchName[0] );
        jsonResponse[patchName] = chainParams.getPatchTimestamp( patchEnum );
    }

    return jsonResponse;
}

#ifdef BITE
Json::Value Debug::debug_getPendingBITE2Transactions() {
    return toJson( m_eth.debugGetPendingBITE2Transactions() );
}
#endif
