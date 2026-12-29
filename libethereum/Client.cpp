/*
    Modifications Copyright (C) 2018-2019 SKALE Labs

    This file is part of cpp-ethereum.

    cpp-ethereum is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    cpp-ethereum is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with cpp-ethereum.  If not, see <http://www.gnu.org/licenses/>.
*/
/** @file Client.cpp
 * @author Gav Wood <i@gavwood.com>
 * @date 2014
 */

#include "Client.h"
#include "Block.h"
#include "Defaults.h"
#include "Executive.h"
#include "SkaleHost.h"
#include "SnapshotAgent.h"
#include "SnapshotStorage.h"
#include "TransactionQueue.h"
#include <libdevcore/Log.h>
#include <boost/filesystem.hpp>

#include <libskale/AmsterdamFixPatch.h>
#include <libskale/SnapshotManager.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>

#include <libdevcore/microprofile.h>

#include <libdevcore/FileSystem.h>
#include <libdevcore/LevelDB.h>
#include <libdevcore/system_usage.h>

#ifdef BITE
#include <libethcore/BITECommon.h>
#endif

#ifdef HISTORIC_STATE
#include <libhistoric/AlethStandardTrace.h>
#include <libhistoric/HistoricState.h>
#include <libhistoric/TraceOptions.h>
#endif

#ifdef FAIR
#include <libskale/BlockRewardsActivationPatch.h>
#endif

#include <libethereum/SchainPatch.h>
#include <libskale/TotalStorageUsedPatch.h>

#include <libskale/State.h>
#include <libskale/UnsafeRegion.h>
#include <skutils/console_colors.h>
#include <json.hpp>

using namespace std;
using namespace dev;
using namespace dev::eth;
namespace fs = boost::filesystem;
using skale::BaseState;
using skale::Permanence;
using skale::State;
using namespace skale::error;

static_assert( BOOST_VERSION >= 106400, "Wrong boost headers version" );

namespace {
std::string filtersToString( h256Hash const& _fs ) {
    std::stringstream str;
    str << "{";
    unsigned i = 0;
    for ( h256 const& f : _fs ) {
        str << ( i++ ? ", " : "" );
        if ( f == PendingChangedFilter )
            str << "pending";
        else if ( f == ChainChangedFilter )
            str << "chain";
        else
            str << f;
    }
    str << "}";
    return str.str();
}

#if ( defined __HAVE_SKALED_LOCK_FILE_INDICATING_CRITICAL_STOP__ )
void create_lock_file_or_fail( const fs::path& dir ) {
    fs::path p = dir / "skaled.lock";
    if ( fs::exists( p ) )
        throw runtime_error( string( "Data dir unclean! Remove " ) + p.string() +
                             " and continue at your own risk!" );
    FILE* fp = fopen( p.c_str(), "w" );
    if ( !fp )
        throw runtime_error(
            string( "Cannot create lock file " ) + p.string() + ": " + strerror( errno ) );
    fclose( fp );
}
void delete_lock_file( const fs::path& dir ) {
    fs::path p = dir / "skaled.lock";
    if ( fs::exists( p ) )
        fs::remove( p );
}
#endif  /// (defined __HAVE_SKALED_LOCK_FILE_INDICATING_CRITICAL_STOP__)

}  // namespace

std::ostream& dev::eth::operator<<( std::ostream& _out, ActivityReport const& _r ) {
    _out << "Since " << toString( _r.since ) << " ("
         << std::chrono::duration_cast< std::chrono::seconds >(
                std::chrono::system_clock::now() - _r.since )
                .count();
    _out << "): " << _r.ticks << "ticks";
    return _out;
}

Client::Client( std::shared_ptr< const ChainParams > _params, int _networkID,
    std::shared_ptr< GasPricer > _gpForAdoption,
    std::shared_ptr< SnapshotManager > _snapshotManager, fs::path const& _dbPath,
    WithExisting _forceAction, TransactionQueue::Limits const& _l )
    : Worker( "Client", 0 ),
      m_bc( _params, _dbPath, true, _forceAction ),
      m_tq( _l ),
      m_gp( _gpForAdoption ? _gpForAdoption : make_shared< TrivialGasPricer >() ),
      m_preSeal( chainParams().getAccountStartNonce() ),
      m_postSeal( chainParams().getAccountStartNonce() ),
      m_working( chainParams().getAccountStartNonce() ),
      m_snapshotAgent( make_shared< SnapshotAgent >(
          _params->getSnapshotIntervalSec(), _snapshotManager, m_debugTracer ) ),
      m_dbPath( _dbPath )
#ifdef HISTORIC_STATE
      ,
      m_blockTraceCache( MAX_BLOCK_TRACES_CACHE_ITEMS, MAX_BLOCK_TRACES_CACHE_SIZE )
#endif
{
#if ( defined __HAVE_SKALED_LOCK_FILE_INDICATING_CRITICAL_STOP__ )
    create_lock_file_or_fail( m_dbPath );
#endif  /// (defined __HAVE_SKALED_LOCK_FILE_INDICATING_CRITICAL_STOP__)

    m_debugTracer.call_on_tracepoint( [this]( const std::string& name ) {
        BOOST_LOG( m_loggerTrace )
            << "TRACEPOINT " << name << " " << m_debugTracer.get_tracepoint_count( name );
    } );

    m_debugHandler = [this]( const std::string& arg ) -> std::string {
        return DebugTracer_handler( arg, this->m_debugTracer );
    };

    init( _forceAction, _networkID );
}


Client::~Client() {
    stopWorking();
}

void Client::stopWorking() {
    // TODO Try this in develop. For hotfix we will keep as is
    //    if ( !Worker::isWorking() )
    //        return;
    Worker::stopWorking();

    if ( m_skaleHost )
        m_skaleHost->stopWorking();  // TODO Find and document a systematic way to start/stop all
                                     // workers
    else
        BOOST_LOG( m_loggerError ) << "Instance of SkaleHost was not properly created.";

    m_snapshotAgent->terminate();

    m_new_block_watch.uninstallAll();
    m_new_pending_transaction_watch.uninstallAll();

    m_signalled.notify_all();  // to wake up the thread from Client::doWork()

    m_bq.stop();  // l_sergiy: added to stop block queue processing

    m_bc.close();
    BOOST_LOG( m_loggerInfo ) << "Blockchain is closed";

#if ( defined __HAVE_SKALED_LOCK_FILE_INDICATING_CRITICAL_STOP__ )
    bool isForcefulExit =
        ( !m_skaleHost || m_skaleHost->exitedForcefully() == false ) ? false : true;
    if ( !isForcefulExit ) {
        delete_lock_file( m_dbPath );
        BOOST_LOG( m_loggerInfo ) << "Deleted lock file "
                                  << boost::filesystem::canonical( m_dbPath ).string() +
                                         std::string( "/skaled.lock" );
    } else {
        BOOST_LOG( m_loggerInfo ) << "ATTENTION:"
                                  << " "
                                  << "Deleted lock file "
                                  << boost::filesystem::canonical( m_dbPath ).string() +
                                         std::string( "/skaled.lock" )
                                  << " after forceful exit";
    }
    BOOST_LOG( m_loggerInfo ).flush();
#endif  /// (defined __HAVE_SKALED_LOCK_FILE_INDICATING_CRITICAL_STOP__)

    terminate();
}


void Client::injectSkaleHost( std::shared_ptr< SkaleHost > _skaleHost ) {
    assert( !m_skaleHost );

    m_skaleHost = _skaleHost;

    if ( !m_skaleHost )
        m_skaleHost = make_shared< SkaleHost >( *this );
    if ( Worker::isWorking() )
        m_skaleHost->startWorking();
}

void Client::populateNewChainStateFromGenesis() {
    // make sure no block processing happens while we are
    // initing the state. This is probably never going to happen anyway
    // since block processing happens very early in Client init
    // but better safe than sorry
    DEV_GUARDED( m_blockImportMutex )
#ifdef HISTORIC_STATE
    m_state = m_state.createStateCopyAndClearCaches();
    m_state.populateFrom( bc().chainParams().getGenesisState() );
    m_state.mutableHistoricState().saveRootForBlockNumber( 0 );  // TODO is it safe to assume
                                                                 // it's 0?
    m_state.mutableHistoricState().db().commit();

#else
    m_state.populateFrom( bc().chainParams().getGenesisState() );
    m_state = m_state.createStateCopyAndClearCaches();
#endif
}


void Client::initStateFromDiskOrGenesis() {
    // write lock so transactions are not processed while state initialized
    // state initialization happens very early at client init but better safe than sorry
    DEV_WRITE_GUARDED( x_working );
#ifdef HISTORIC_STATE
    // Check if If the historic state databases do not yet exist
    bool historicStateExists = fs::exists(
        fs::path( std::string( m_dbPath.string() ).append( "/" ).append( HISTORIC_STATE_DIR ) ) );
#endif

    m_state = State( chainParams().getAccountStartNonce(), m_dbPath, bc().genesisHash(),
        BaseState::PreExisting, chainParams().getAccountInitialFunds()
#ifndef FAIR
                                    ,
        chainParams().getContractStorageLimit()
#endif
#ifdef HISTORIC_STATE
            ,
        chainParams().getMaxHistoricStateDbSize()
#endif
    );


    if ( m_state.empty() ) {
        // Saving legacy transaction receipts empty value
        // to be compatible with < 4.0.0 zero block versions
        // Skip if ClearPartialReceiptsPatch is enabled from genesis (activation timestamp == 1)
        time_t patchActivation =
            chainParams().getPatchTimestamp( SchainPatchEnum::ClearPartialReceiptsPatch );
        bool patchEnabledFromGenesis = ( patchActivation == 1 );
        if ( !patchEnabledFromGenesis ) {
            BOOST_LOG( m_loggerInfo ) << "Saving legacy transaction receipts for empty state";
            m_state.safeCommitZeroBlockLegacyPartialTransactionReceipts();
        }
        populateNewChainStateFromGenesis();
    } else {
#ifdef HISTORIC_STATE
        // if SKALE state exists but historic state does not, we need to populate the historic state
        // from SKALE state
        if ( !historicStateExists ) {
            m_state.mutableHistoricState().db().setCommitOnEveryInsert( true );
            m_state.populateHistoricStateFromSkaleState();
            m_state.mutableHistoricState().db().setCommitOnEveryInsert( false );
        }
#endif
    }
}


void Client::init( WithExisting _forceAction, u256 _networkId ) {
    DEV_TIMED_FUNCTION_ABOVE( 500 );
    m_networkId = _networkId;

    initStateFromDiskOrGenesis();

    // LAZY. TODO: move genesis state construction/commiting to stateDB opening and have this
    // just take the root from the genesis block.

    m_preSeal = bc().genesisBlock( m_state );

    m_postSeal = m_preSeal;

    m_bq.setChain( bc() );

    m_lastGetWork = std::chrono::system_clock::now() - chrono::seconds( 30 );
    m_tqReady = m_tq.onReady( [this]() { this->onTransactionQueueReady(); } );
    m_tqReplaced = m_tq.onReplaced( [this]( h256 const& ) { m_needStateReset = true; } );
    m_bqReady = m_bq.onReady( [this]() { this->onBlockQueueReady(); } );
    m_bq.setOnBad( [this]( Exception& ex ) { this->onBadBlock( ex ); } );
    bc().setOnBad( [this]( Exception& ex ) { this->onBadBlock( ex ); } );
    bc().setOnBlockImport( [this]( BlockHeader const& _info ) {
        if ( m_skaleHost )
            m_skaleHost->onBlockImported( _info );
        m_onBlockImport( _info );
    } );

    if ( _forceAction == WithExisting::Rescue )
        bc().rescue( m_state );

    // Load the fork patch timestamps before the first stored header is decoded below: the header
    // layout depends on them (London adds baseFeePerGas, Shanghai adds withdrawalsRoot).
    SchainPatch::init( chainParams() );

    m_gp->update( bc() );

    if ( m_dbPath.size() )
        Defaults::setDBPath( m_dbPath );

    if ( chainParams().getNodeGroups().size() > 0 ) {
        initHistoricGroupIndex();
    } else {
        BOOST_LOG( m_loggerInfo ) << "Empty node groups in config. "
                                     "This is OK in tests but not OK in production";
    }

    // init snapshots for not newly created chains
    if ( number() ) {
        m_snapshotAgent->init( number(), blockInfo( hashFromNumber( 1 ) ).timestamp() );
        m_snapshotAgentInited = true;
    }

    // when we start, we create a read only State DB snap to be used in eth calls
    // after that, new snaps are created after each block is processed

    m_state.createReadOnlyStateDBSnap( number() );

    SchainPatch::useLatestBlockTimestamp( blockChain().info().timestamp() );
#ifndef FAIR
    if ( chainParams().getNodeGroups().size() > 0 )
        updateHistoricGroupIndexOnStartup();
#endif
    TotalStorageUsedPatch::init( this );
    // HACK Needed to set env var for consensus
    AmsterdamFixPatch::isEnabled( *this );
#ifdef FAIR
    BlockRewardsActivationPatch::init( this );
#endif

#ifdef BITE
    // the pending CTXs are saved with every block once Bite2Patch is on
    // (BlockChain::insertBlockAndExtras), so they are loaded back under the same condition
    if ( Bite2Patch::isEnabledInWorkingBlock() ||
         SingleStateCommitPerBlockPatch::isEnabledInWorkingBlock() )
        m_tq.setBITE2QueueOnInit( bc().pendingCTXsList() );
#endif

    initCPUUSage();

    doWork( false );
}

ImportResult Client::queueBlock( bytes const& _block, bool _isSafe ) {
    if ( m_bq.status().verified + m_bq.status().verifying + m_bq.status().unverified > 10000 ) {
        MICROPROFILE_SCOPEI( "Client", "queueBlock sleep 500", MP_DIMGRAY );
        this_thread::sleep_for( std::chrono::milliseconds( 500 ) );
    }
    return m_bq.import( &_block, _isSafe );
}

tuple< ImportRoute, bool, unsigned > Client::syncQueue( unsigned _max ) {
    Worker::stopWorking();
    return bc().sync( m_bq, m_state, _max );
}

void Client::onBadBlock( Exception& _ex ) const {
    // BAD BLOCK
    bytes const* block = boost::get_error_info< errinfo_block >( _ex );
    if ( !block ) {
        BOOST_LOG( m_loggerWarning )
            << "ODD: onBadBlock called but exception (" << _ex.what() << ") has no block in it.";
        BOOST_LOG( m_loggerWarning ) << boost::diagnostic_information( _ex );
        return;
    }

    badBlock( *block, _ex.what() );
}

void Client::callQueuedFunctions() {
    while ( true ) {
        function< void() > f;
        DEV_WRITE_GUARDED( x_functionQueue )
        if ( !m_functionQueue.empty() ) {
            f = m_functionQueue.front();
            m_functionQueue.pop();
        }
        if ( f )
            f();
        else
            break;
    }
}

u256 Client::networkId() const {
    return m_networkId;
}

void Client::setNetworkId( u256 const& _n ) {
    m_networkId = _n;
    // TODO Notify host somehow
}

bool Client::isSyncing() const {
    return false;
    // TODO Ask here some special sync component
}

bool Client::isMajorSyncing() const {
    return false;
    // TODO Ask here some special sync component
}

// TODO make Client not-Worker, remove all this stuff! (doWork, etc..)
void Client::startedWorking() {
    // Synchronise the state according to the head of the block chain.
    // TODO: currently it contains keys for *all* blocks. Make it remove old ones.
    BOOST_LOG( m_loggerTrace ) << "startedWorking()";

    DEV_GUARDED( m_blockImportMutex ) {
        DEV_WRITE_GUARDED( x_preSeal )
        m_preSeal.sync( bc() );
        DEV_READ_GUARDED( x_preSeal ) {
            DEV_WRITE_GUARDED( x_working )
            m_working = m_preSeal;
            DEV_WRITE_GUARDED( x_postSeal )
            m_postSeal = m_preSeal;
        }
    }
}

void Client::doneWorking() {
    // Synchronise the state according to the head of the block chain.
    // TODO: currently it contains keys for *all* blocks. Make it remove old ones.

    DEV_GUARDED( m_blockImportMutex ) {
        DEV_WRITE_GUARDED( x_preSeal )
        m_preSeal.sync( bc() );
        DEV_READ_GUARDED( x_preSeal ) {
            DEV_WRITE_GUARDED( x_working )
            m_working = m_preSeal;
            DEV_WRITE_GUARDED( x_postSeal )
            m_postSeal = m_preSeal;
        }
    }
}

void Client::executeInMainThread( function< void() > const& _function ) {
    DEV_WRITE_GUARDED( x_functionQueue )
    m_functionQueue.push( _function );
    m_signalled.notify_all();
}

void Client::clearPending() {
    DEV_WRITE_GUARDED( x_postSeal ) {
        if ( !m_postSeal.pending().size() )
            return;
        m_tq.clear();
        DEV_READ_GUARDED( x_preSeal )
        m_postSeal = m_preSeal;
    }

    startSealing();
    h256Hash changeds;
    noteChanged( changeds );
}

void Client::appendFromNewPending(
    TransactionReceipt const& _receipt, h256Hash& io_changed, h256 _sha3 ) {
    Guard l( x_filtersWatches );
    io_changed.insert( PendingChangedFilter );
    m_specialFilters.at( PendingChangedFilter ).push_back( _sha3 );
    for ( pair< h256 const, InstalledFilter >& i : m_filters ) {
        // acceptable number.
        auto m = i.second.filter.matches( _receipt );
        if ( m.size() ) {
            // filter catches them
            for ( LogEntry const& l : m )
                i.second.changes_.push_back( LocalisedLogEntry( l ) );
            io_changed.insert( i.first );
        }
    }
}

void Client::appendFromBlock( h256 const& _block, BlockPolarity _polarity, h256Hash& io_changed ) {
    // TODO: more precise check on whether the txs match.
    auto receipts = bc().receipts( _block ).receipts;

    Guard l( x_filtersWatches );
    io_changed.insert( ChainChangedFilter );
    m_specialFilters.at( ChainChangedFilter ).push_back( _block );
    for ( pair< h256 const, InstalledFilter >& i : m_filters ) {
        // acceptable number & looks like block may contain a matching log entry.
        for ( size_t j = 0; j < receipts.size(); j++ ) {
            auto tr = receipts[j];
            auto m = i.second.filter.matches( tr );
            if ( m.size() ) {
                auto transactionHash = transaction( _block, j ).sha3();
                // filter catches them
                for ( LogEntry const& l : m )
                    i.second.changes_.push_back( LocalisedLogEntry( l, _block,
                        ( BlockNumber ) bc().number( _block ), transactionHash, j, 0, _polarity ) );
                io_changed.insert( i.first );
            }
        }
    }
}

unsigned static const c_syncMin = 1;
unsigned static const c_syncMax = 1000;
double static const c_targetDuration = 1;

void Client::syncBlockQueue() {
    //  cdebug << "syncBlockQueue()";

    ImportRoute ir;
    unsigned count;
    Timer t;
    tie( ir, m_syncBlockQueue, count ) = bc().sync( m_bq, m_state, m_syncAmount );
    double elapsed = t.elapsed();

    if ( count ) {
        BOOST_LOG( m_loggerInfo ) << count << " blocks imported in " << unsigned( elapsed * 1000 )
                                  << " ms (" << ( count / elapsed ) << " blocks/s) in #"
                                  << bc().number();
    }

    if ( elapsed > c_targetDuration * 1.1 && count > c_syncMin )
        m_syncAmount = max( c_syncMin, count * 9 / 10 );
    else if ( count == m_syncAmount && elapsed < c_targetDuration * 0.9 &&
              m_syncAmount < c_syncMax )
        m_syncAmount = min( c_syncMax, m_syncAmount * 11 / 10 + 1 );
    if ( ir.liveBlocks.empty() )
        return;
    onChainChanged( ir );
}

size_t Client::importTransactionsAsBlock( const Transactions& _transactions,
#ifdef BITE
    DecryptedTransactions _decryptedTransactions,
#endif
    u256 _gasPrice,
#ifdef FAIR
    uint64_t _winningNodeIndex,
#endif
    uint64_t _timestamp, Block::OnTransactionConsumed const& _onTransactionConsumed,
    bool* _needsQueueReadyNotification, u256 _prevRandao ) {
    // on schain creation, SnapshotAgent needs timestamp of block 1
    // so we use this HACK
    // pass block number 0 as for bigger BN it is initialized in init()
    if ( !m_snapshotAgentInited ) {
        m_snapshotAgent->init( 0, _timestamp );
        m_snapshotAgentInited = true;
    }
    m_snapshotAgent->finishHashComputingAndUpdateHashesIfNeeded( _timestamp );

#ifdef FAIR
    // get winning node address
    Address winningNodeAddressToReward = getWinningNodeBeneficiary( _winningNodeIndex );
    {
        DEV_WRITE_GUARDED( x_working )
        // set block author as winning node address
        m_working.safeSetAuthor( winningNodeAddressToReward );
    }
#endif

#ifdef BITE
    {
        // store encrypted transactions
        DEV_WRITE_GUARDED( x_working )
        m_working.setDecryptedTransactionDataFields( _decryptedTransactions );
    }
#endif

    size_t cntSucceeded = 0;
    cntSucceeded = syncTransactions( _transactions, _gasPrice, _timestamp, _onTransactionConsumed,
        _needsQueueReadyNotification, _prevRandao );
    sealUnconditionally( false );
    importWorkingBlock();

    SchainPatch::useLatestBlockTimestamp( blockChain().info().timestamp() );

    if ( !UnsafeRegion::isActive() ) {
        BOOST_LOG( m_loggerTrace )
            << "Total unsafe time so far = "
            << std::chrono::duration_cast< std::chrono::seconds >( UnsafeRegion::getTotalTime() )
                   .count()
            << " seconds";
    } else
        BOOST_LOG( m_loggerWarning ) << "Warning: UnsafeRegion still active!";

#ifndef FAIR
    if ( chainParams().getNodeGroups().size() > 0 ) {
        bool groupIndexUpdated = updateHistoricGroupIndex();
#ifdef BITE
        // consensus reads the epoch id for the next block after this block is imported
        if ( groupIndexUpdated && m_skaleHost )
            m_skaleHost->setConsensusEpochId( getCurrentEpochId() );
#endif
        ( void ) groupIndexUpdated;
    }
#endif

#ifdef FAIR
    BOOST_LOG( m_loggerInfo ) << "Reward receiver for block " << number() << ": "
                              << winningNodeAddressToReward << " (index " << _winningNodeIndex
                              << ")";
#endif
    m_snapshotAgent->doSnapshotIfNeeded( number(), _timestamp );

    tick();

    return cntSucceeded;
}

#ifdef BITE

bool Client::isCommitteeRotationSoon() const {
    auto currentGroupIndex = historicGroupIndex.load();
    if ( currentGroupIndex + 1 >= chainParams().getNodeGroups().size() )
        // there is no next group thus no rotation
        return false;

    const uint64_t nextCommitteeStartTs = getCommitteeStartTs( currentGroupIndex + 1 );
    const uint64_t currentTimestamp = static_cast< uint64_t >( bc().info().timestamp() );

    if ( nextCommitteeStartTs > currentTimestamp &&
         nextCommitteeStartTs - currentTimestamp < MIN_COMMITTEE_ROTATION_INTERVAL_SEC )
        return true;
    return false;
}

std::pair< std::array< std::string, 4 >, uint64_t > Client::getNextCommitteeBITEInfo() const {
    auto currentGroupIndex = historicGroupIndex.load();
    if ( currentGroupIndex + 1 >= chainParams().getNodeGroups().size() )
        throw std::out_of_range( "Couldn't get next committee info" );
    return { chainParams().getBlsPublicKeyForHistoricGroup( currentGroupIndex + 1 ),
        currentGroupIndex + 1 };
}

#ifdef FAIR
Address Client::getWinningNodeBeneficiary( uint64_t _winningNodeIndex ) const {
    if ( _winningNodeIndex > 0 ) {
        return bc().chainParams().getNodeBeneficiaryInHistoricGroup(
            historicGroupIndex, _winningNodeIndex );
    } else {
        return Block::DEFAULT_BLOCK_OWNER_ADDRESS;
    }
}

bool Client::updateGroupIfNeeded() {
    return bc().updateGroupIfNeeded();
}
#endif  // FAIR

#endif  // BITE

size_t Client::syncTransactions( const Transactions& _transactions, u256 _gasPrice,
    uint64_t _timestamp, Block::OnTransactionConsumed const& _onTransactionConsumed,
    bool* _needsQueueReadyNotification, u256 _prevRandao ) {
    assert( m_skaleHost );

    while ( m_working.isSealed() ) {
        BOOST_LOG( m_loggerInfo ) << "m_working.isSealed. sleeping";
        usleep( 1000 );
    }

    resyncStateFromChain();

    Timer timer;

    TransactionReceipts newPendingReceipts;
    unsigned goodReceipts;
    bool needsQueueReadyNotification = false;

    DEV_WRITE_GUARDED( x_working ) {
        if ( LondonForkPatch::isEnabledWhen( static_cast< time_t >( _timestamp ) ) &&
             m_working.isSealed() )
            BOOST_THROW_EXCEPTION(
                InvalidOperationOnSealedBlock() << errinfo_comment(
                    "Client::syncTransactions: working block is still sealed after waiting" ) );
        u256 baseFeePerGas = 0;

#ifdef HISTORIC_STATE
        m_state.mutableHistoricState().rotateDbsIfNeeded( m_working.info().number() );
#endif

        if ( LondonForkPatch::isEnabledWhen( static_cast< time_t >( _timestamp ) ) ) {
            baseFeePerGas = _gasPrice;
            if ( baseFeePerGas == 0 )
                baseFeePerGas = 1;
        }

        tie( newPendingReceipts, goodReceipts, needsQueueReadyNotification ) =
            m_working.syncEveryone( bc(), _transactions, _timestamp, _gasPrice, baseFeePerGas,
                _onTransactionConsumed, _prevRandao );
        m_state = m_state.createStateCopyAndClearCaches();
#ifdef HISTORIC_STATE
        // make sure the trie in new state object points to the new state root
        HistoricState& hs = m_working.mutableState().mutableHistoricState();
        m_state.mutableHistoricState().setRoot( hs.globalRoot(), hs.globalRootBlockNumber() );
#endif
    }

    DEV_READ_GUARDED( x_working )
    DEV_WRITE_GUARDED( x_postSeal )
    m_postSeal = m_working;

    if ( _needsQueueReadyNotification )
        *_needsQueueReadyNotification = needsQueueReadyNotification;

    // Tell farm about new transaction (i.e. restart mining).
    onPostStateChanged();

    // Tell network about the new transactions.
    m_skaleHost->noteNewTransactions();

    BOOST_LOG( m_loggerTrace ) << "Processed " << newPendingReceipts.size() << " transactions in "
                               << timer.elapsed() * 1000 << "(" << ( bool ) m_syncTransactionQueue
                               << ")";

#ifdef HISTORIC_STATE
    BOOST_LOG( m_loggerInfo )
        << "HSCT: " << m_working.mutableState().mutableHistoricState().getAndResetBlockCommitTime();
#endif
    return goodReceipts;
}

void Client::onDeadBlocks( h256s const& _blocks, h256Hash& io_changed ) {
    // insert transactions that we are declaring the dead part of the chain
    for ( auto const& h : _blocks ) {
        BOOST_LOG( m_loggerTrace ) << "Dead block: " << h;
        for ( auto const& t : bc().transactions( h ) ) {
            Transaction tx( t, CheckTransaction::None );
            BOOST_LOG( m_loggerTrace ) << "Resubmitting dead-block transaction " << tx;
            m_tq.import( tx, IfDropped::Retry, chainParams().isMultiTransactionModeEnabled(),
                state().getNonce( tx.sender() ) );
        }
    }

    for ( auto const& h : _blocks )
        appendFromBlock( h, BlockPolarity::Dead, io_changed );
}

void Client::onNewBlocks( h256s const& _blocks, h256Hash& io_changed ) {
    assert( m_skaleHost );

    m_skaleHost->noteNewBlocks();

    for ( auto const& h : _blocks )
        appendFromBlock( h, BlockPolarity::Live, io_changed );
}

void Client::resyncStateFromChain() {
    DEV_READ_GUARDED( x_working )
    if ( bc().currentHash() == m_working.info().parentHash() )
        return;

    restartMining();
}

void Client::restartMining() {
    bool preChanged = false;
    Block newPreMine( chainParams().getAccountStartNonce() );
    DEV_READ_GUARDED( x_preSeal )
    newPreMine = m_preSeal;

    m_state = m_state.createStateCopyAndClearCaches();
    preChanged = newPreMine.sync( bc(), m_state );

    if ( preChanged || m_postSeal.author() != m_preSeal.author() ) {
        // Pending simulations (eth_call/eth_estimateGas execute against the working
        // block) must see the same prevRandao a real next block would carry, not the
        // zero placeholder populateFromParent writes.
        if ( m_skaleHost )
            newPreMine.applyPrevRandao( m_skaleHost->getPrevRandaoForPendingBlock() );
        DEV_WRITE_GUARDED( x_preSeal )
        m_preSeal = newPreMine;
        DEV_WRITE_GUARDED( x_working )
        m_working = newPreMine;
        DEV_READ_GUARDED( x_postSeal )
        if ( !m_postSeal.isSealed() || m_postSeal.info().hash() != newPreMine.info().parentHash() )
            for ( auto const& t : m_postSeal.pending() ) {
                BOOST_LOG( m_loggerTrace ) << "Resubmitting post-seal transaction " << t;
                auto ir = m_tq.import( t, IfDropped::Retry,
                    chainParams().isMultiTransactionModeEnabled(), state().getNonce( t.sender() ) );
                if ( ir != ImportResult::Success )
                    onTransactionQueueReady();
            }
        DEV_READ_GUARDED( x_working ) DEV_WRITE_GUARDED( x_postSeal ) m_postSeal = m_working;

        onPostStateChanged();
    }

    // Quick hack for now - the TQ at this point already has the prior pending transactions in it;
    // we should resync with it manually until we are stricter about what constitutes "knowing".
    onTransactionQueueReady();
}

void Client::resetState() {
    Block newPreMine( chainParams().getAccountStartNonce() );
    DEV_READ_GUARDED( x_preSeal )
    newPreMine = m_preSeal;

    DEV_WRITE_GUARDED( x_working )
    m_working = newPreMine;
    DEV_READ_GUARDED( x_working ) DEV_WRITE_GUARDED( x_postSeal ) m_postSeal = m_working;

    onPostStateChanged();
    onTransactionQueueReady();
}

void Client::onChainChanged( ImportRoute const& _ir ) {
    h256Hash changeds;
    onDeadBlocks( _ir.deadBlocks, changeds );

    onNewBlocks( _ir.liveBlocks, changeds );
    if ( !isMajorSyncing() )
        resyncStateFromChain();
    noteChanged( changeds );
}

bool Client::remoteActive() const {
    return chrono::system_clock::now() - m_lastGetWork < chrono::seconds( 30 );
}

void Client::onPostStateChanged() {
    BOOST_LOG( m_loggerTrace ) << "Post state changed.";
    m_signalled.notify_all();
    m_remoteWorking = false;
}

void Client::startSealing() {
    if ( m_wouldSeal == true )
        return;
    BOOST_LOG( m_loggerInfo ) << "Client::startSealing: " << author();
    if ( author() ) {
        m_wouldSeal = true;
        m_signalled.notify_all();
    } else
        BOOST_LOG( m_loggerInfo ) << "You need to set an author in order to seal!";
}

void Client::rejigSealing() {
    if ( ( wouldSeal() || remoteActive() ) && !isMajorSyncing() ) {
        if ( sealEngine()->shouldSeal( this ) ) {
            m_wouldButShouldnot = false;

            BOOST_LOG( m_loggerTrace ) << "Rejigging seal engine...";
            DEV_WRITE_GUARDED( x_working ) {
                if ( m_working.isSealed() ) {
                    BOOST_LOG( m_loggerInfo ) << "Tried to seal sealed block...";
                    return;
                }
                // TODO is that needed? we have "Generating seal on" below
                BOOST_LOG( m_loggerTrace ) << "Starting to seal block"
                                           << " #" << m_working.info().number();

                // TODO Deduplicate code
                dev::h256 stateRootToSet;
                if ( m_snapshotAgent->getOneBeforeLatestSnapshotBlockNumer() > 0 ) {
                    dev::h256 stateRootHash = this->m_snapshotAgent->getSnapshotHash(
                        m_snapshotAgent->getOneBeforeLatestSnapshotBlockNumer() );
                    stateRootToSet = stateRootHash;
                }
                // propagate current
                else if ( this->number() > 0 ) {
                    stateRootToSet =
                        blockInfo( this->hashFromNumber( this->number() ) ).stateRoot();
                } else {
                    stateRootToSet = Client::empty_str_hash;
                }

                m_working.commitToSeal( bc(), m_extraData, stateRootToSet );
            }
            DEV_READ_GUARDED( x_working ) {
                DEV_WRITE_GUARDED( x_postSeal )
                m_postSeal = m_working;
                m_sealingInfo = m_working.info();
            }

            if ( wouldSeal() ) {
                sealEngine()->onSealGenerated( [this]( bytes const& _header ) {
                    BOOST_LOG( m_loggerInfo )
                        << "Block sealed"
                        << " #" << BlockHeader( _header, HeaderData ).number();
                    if ( this->submitSealed( _header ) )
                        m_onBlockSealed( _header );
                    else
                        BOOST_LOG( m_loggerInfo ) << "Submitting block failed...";
                } );
                BOOST_LOG( m_loggerTrace )
                    << "Generating seal on " << m_sealingInfo.hash( WithoutSeal ) << " #"
                    << m_sealingInfo.number();
                sealEngine()->generateSeal( m_sealingInfo );
            }
        } else
            m_wouldButShouldnot = true;
    }
    if ( !m_wouldSeal )
        sealEngine()->cancelGeneration();
}

void Client::sealUnconditionally( bool submitToBlockChain ) {
    m_wouldButShouldnot = false;

    BOOST_LOG( m_loggerTrace ) << "Rejigging seal engine...";
    DEV_WRITE_GUARDED( x_working ) {
        if ( m_working.isSealed() ) {
            BOOST_LOG( m_loggerInfo ) << "Tried to seal sealed block...";
            return;
        }
        // TODO is that needed? we have "Generating seal on" below
        BOOST_LOG( m_loggerTrace ) << "Starting to seal block"
                                   << " #" << m_working.info().number();
        // latest hash is really updated after NEXT snapshot already started hash computation
        // TODO Deduplicate code
        dev::h256 stateRootToSet;
        if ( m_snapshotAgent->getOneBeforeLatestSnapshotBlockNumer() > 0 ) {
            dev::h256 stateRootHash = this->m_snapshotAgent->getSnapshotHash(
                m_snapshotAgent->getOneBeforeLatestSnapshotBlockNumer() );
            stateRootToSet = stateRootHash;
        }
        // propagate current
        else if ( this->number() > 0 ) {
            stateRootToSet = blockInfo( this->hashFromNumber( this->number() ) ).stateRoot();
        } else {
            stateRootToSet = Client::empty_str_hash;
        }

        stateRootToSet = AmsterdamFixPatch::overrideStateRoot( *this ) != dev::h256() ?
                             AmsterdamFixPatch::overrideStateRoot( *this ) :
                             stateRootToSet;

        m_working.commitToSeal( bc(), m_extraData, stateRootToSet );
    }
    DEV_READ_GUARDED( x_working ) {
        DEV_WRITE_GUARDED( x_postSeal )
        m_postSeal = m_working;
        m_sealingInfo = m_working.info();
    }


    // TODO Remove unnecessary de/serializations
    RLPStream headerRlp;
    m_sealingInfo.streamRLP( headerRlp );
    const bytes& header = headerRlp.out();
    BlockHeader header_struct( header, HeaderData );
    BOOST_LOG( m_loggerInfo ) << "Block sealed"
                              << " #" << header_struct.number() << " (" << header_struct.hash()
                              << ")";
    std::stringstream ssBlockStats;
    ssBlockStats << "Block stats:"
                 << "BN:" << number() << ":BTS:" << bc().info().timestamp()
                 << ":TXS:" << TransactionBase::howMany() << ":HDRS:" << BlockHeader::howMany()
                 << ":LOGS:" << LogEntry::howMany() << ":SENGS:" << SealEngineBase::howMany()
                 << ":TXRS:" << TransactionReceipt::howMany() << ":BLCKS:" << Block::howMany()
                 << ":ACCS:" << Account::howMany() << ":BQS:" << BlockQueue::howMany()
                 << ":BDS:" << BlockDetails::howMany() << ":TSS:" << TransactionSkeleton::howMany()
                 << ":UTX:" << 0 << ":VTX:" << TransactionQueue::VerifiedTransaction::howMany()
                 << ":CMM:" << bc().getTotalCacheMemory()
                 << ":KDS:" << db::LevelDB::getKeyDeletesStats();
    if ( number() % 1000 == 0 ) {
        ssBlockStats << ":RAM:" << getRAMUsage();
        ssBlockStats << ":CPU:" << getCPUUsage();
    }
    BOOST_LOG( m_loggerInfo ) << ssBlockStats.str();

    if ( submitToBlockChain ) {
        if ( this->submitSealed( header ) )
            m_onBlockSealed( header );
        else
            BOOST_LOG( m_loggerInfo ) << "Submitting block failed...";
    } else {
        UpgradableGuard l( x_working );
        {
            UpgradeGuard l2( l );
            if ( m_working.sealBlock( header ) ) {
                m_onBlockSealed( header );
            } else {
                BOOST_LOG( m_loggerInfo ) << "Sealing block failed...";
            }
        }
        DEV_WRITE_GUARDED( x_postSeal )
        m_postSeal = m_working;
    }
}

void Client::importWorkingBlock() {
    DEV_READ_GUARDED( x_working );
    ImportRoute importRoute = bc().import( m_working );
    m_new_block_watch.invoke( m_working );
    onChainChanged( importRoute );
}

void Client::noteChanged( h256Hash const& _filters ) {
    Guard l( x_filtersWatches );
    if ( _filters.size() )
        BOOST_LOG( m_loggerWatch ) << "noteChanged: " << filtersToString( _filters );
    // accrue all changes left in each filter into the watches.
    for ( auto& w : m_watches )
        if ( _filters.count( w.second.id ) ) {
            if ( m_filters.count( w.second.id ) ) {
                BOOST_LOG( m_loggerWatch ) << w.first << " " << w.second.id.abridged();
                w.second.append_changes( m_filters.at( w.second.id ).changes_ );
            } else if ( m_specialFilters.count( w.second.id ) )
                for ( h256 const& hash : m_specialFilters.at( w.second.id ) ) {
                    BOOST_LOG( m_loggerWatch )
                        << w.first << " "
                        << ( w.second.id == PendingChangedFilter ? "pending" :
                               w.second.id == ChainChangedFilter ? "chain" :
                                                                   "???" );
                    w.second.append_changes( LocalisedLogEntry( SpecialLogEntry, hash ) );
                }
        }
    // clear the filters now.
    for ( auto& i : m_filters )
        i.second.changes_.clear();
    for ( auto& i : m_specialFilters )
        i.second.clear();
}

void Client::doWork( bool _doWait ) {
    bool t = true;
    if ( m_syncBlockQueue.compare_exchange_strong( t, false ) )
        syncBlockQueue();

    if ( m_needStateReset ) {
        resetState();
        m_needStateReset = false;
    }

    t = true;
    bool isSealed = false;
    DEV_READ_GUARDED( x_working )
    isSealed = m_working.isSealed();

    // SKALE Mine only empty blocks! (for tests passing/account balancing)
    rejigSealing();

    callQueuedFunctions();

    DEV_READ_GUARDED( x_working )
    isSealed = m_working.isSealed();
    // If the block is sealed, we have to wait for it to tickle through the block queue
    // (which only signals as wanting to be synced if it is ready).
    if ( !m_syncBlockQueue && ( _doWait || isSealed ) && isWorking() ) {
        MICROPROFILE_SCOPEI( "Client", "m_signalled.wait_for", MP_DIMGRAY );
        std::unique_lock< std::mutex > l( x_signalled );
        m_signalled.wait_for( l, chrono::seconds( 1 ) );
    }
}

void Client::tick() {
    if ( chrono::system_clock::now() - m_lastTick > chrono::seconds( 1 ) ) {
        m_report.ticks++;
        checkWatchGarbage();
        m_bq.tick();
        m_lastTick = chrono::system_clock::now();
        if ( m_report.ticks == 15 )
            BOOST_LOG( m_loggerTrace ) << activityReport();
    }
}

void Client::checkWatchGarbage() {
    if ( chrono::system_clock::now() - m_lastGarbageCollection > chrono::seconds( 5 ) ) {
        // watches garbage collection
        vector< unsigned > toUninstall;
        DEV_GUARDED( x_filtersWatches )
        for ( auto key : keysOf( m_watches ) )
            if ( ( !m_watches[key].isWS() ) &&
                 m_watches[key].lastPoll != chrono::system_clock::time_point::max() &&
                 chrono::system_clock::now() - m_watches[key].lastPoll >
                     chrono::seconds( 20 ) )  // NB Was 200 for debugging. Normal value is 20!
            {
                toUninstall.push_back( key );
                BOOST_LOG( m_loggerTrace )
                    << "GC: Uninstall " << key << " ("
                    << chrono::duration_cast< chrono::seconds >(
                           chrono::system_clock::now() - m_watches[key].lastPoll )
                           .count()
                    << " s old)";
            }
        for ( auto i : toUninstall )
            uninstallWatch( i );

        // blockchain GC
        bc().garbageCollect();

        m_lastGarbageCollection = chrono::system_clock::now();
    }
}

void Client::prepareForTransaction() {
    startWorking();
}


#ifdef HISTORIC_STATE
Block Client::blockByNumber( BlockNumber _h ) const {
    try {
        auto hash = ClientBase::hashFromNumber( _h );

        if ( _h == LatestBlock || _h == PendingBlock ) {
            _h = bc().number();
        }

        // blockByNumber is only used for reads
        auto readState = m_state.createReadOnlySnapBasedCopy();
        readState.mutableHistoricState().setRootByBlockNumber( this->blockInfo( hash ).number() );

        // removed m_blockImportMutex here
        // this function doesn't interact with latest block so the mutex isn't needed
        return Block( bc(), hash, readState );
    } catch ( Exception& ex ) {
        ex << errinfo_block( bc().block( bc().currentHash() ) );
        onBadBlock( ex );
        return Block( bc() );
    }
}
#endif

void Client::flushTransactions() {
    doWork();
}

Transactions Client::pending() const {
    return m_tq.topTransactions( m_tq.status().current );
}

SyncStatus Client::syncStatus() const {
    if ( !m_skaleHost )
        BOOST_THROW_EXCEPTION( std::runtime_error( "SkaleHost was not initialized" ) );
    return m_skaleHost->syncStatus();
}

TransactionSkeleton Client::populateTransactionWithDefaults( TransactionSkeleton const& _t ) const {
    TransactionSkeleton ret( _t );

    // Default gas value meets the intrinsic gas requirements of both
    // send value and create contract transactions and is the same default
    // value used by geth and testrpc.
    const u256 defaultTransactionGas = 90000;
    if ( ret.nonce == Invalid256 ) {
        Block block = getReadOnlyLatestBlockCopy();
        ret.nonce = max< u256 >( block.transactionsFrom( ret.from ), m_tq.maxNonce( ret.from ) );
    }
    if ( ret.gasPrice == Invalid256 )
        ret.gasPrice = gasBidPrice();
    if ( ret.gas == Invalid256 )
        ret.gas = defaultTransactionGas;

    return ret;
}

bool Client::submitSealed( bytes const& _header ) {
    bytes newBlock;
    {
        UpgradableGuard l( x_working );
        {
            UpgradeGuard l2( l );
            if ( !m_working.sealBlock( _header ) )
                return false;
        }
        DEV_WRITE_GUARDED( x_postSeal )
        m_postSeal = m_working;
        newBlock = m_working.blockData();
    }

    // OPTIMISE: very inefficient to not utilise the existing OverlayDB in m_postSeal that contains
    // all trie changes.
    return queueBlock( newBlock, true ) == ImportResult::Success;
}

h256 Client::submitTransaction( TransactionSkeleton const& _t, Secret const& _secret ) {
    TransactionSkeleton ts = populateTransactionWithDefaults( _t );
    ts.from = toAddress( _secret );
    Transaction t( ts, _secret );
    auto result = importTransaction( t, TransactionBroadcast::BroadcastToAll );

    return result;
}

h256 Client::importTransaction( Transaction const& _t, TransactionBroadcast _txOrigin ) {
    prepareForTransaction();

    // Use the Executive to perform basic validation of the transaction
    // (e.g. transaction signature, account balance) using the state of
    // the latest block in the client's blockchain. This can throw but
    // we'll catch the exception at the RPC level.

    // throws in case of error
    State state;
    u256 gasBidPrice;

    state = this->state().createReadOnlySnapBasedCopy();
    gasBidPrice = this->gasBidPrice();


#ifndef FAIR
    // We need to check external gas under mutex to be sure about current block number
    // correctness
    const_cast< Transaction& >( _t ).checkOutExternalGas(
        chainParams(), bc().info().timestamp(), number() );
#endif

    Executive::verifyTransaction( _t, bc().info().timestamp(),
        bc().number() ? this->blockInfo( bc().currentHash() ) : bc().genesis(), state,
        chainParams(), 0, gasBidPrice, chainParams().isMultiTransactionModeEnabled() );

#ifdef BITE
    // invalid BITE transactions should not be added to txn queue
    // only validate in production setup
    if ( dev::bite::isCiphertextValidationEnabled )
        _t.checkAndValidateBITETransaction( historicGroupIndex,
            ProtocolHardeningV1Patch::isEnabledWhen( bc().info().timestamp() ) );

    if ( Bite2Patch::isEnabledInWorkingBlock() && _t.isCTX() ) {
        // someone tried to submit CTX through regular transaction flow
        // such transaction must be rejected
        BOOST_THROW_EXCEPTION(
            IllegalCTXSubmission() << errinfo_comment( "Illegal attempt to submit CTX" ) );
    }
#endif  // BITE

    ImportResult res;
    auto stateNonce = state.getNonce( _t.sender() );
    bool const allowFutureQueue = chainParams().isMultiTransactionModeEnabled();
    res = m_tq.import( _t, IfDropped::Ignore, allowFutureQueue, stateNonce );

    switch ( res ) {
    case ImportResult::Success:
        break;
    case ImportResult::ZeroSignature:
        BOOST_THROW_EXCEPTION( ZeroSignatureTransaction() );
    case ImportResult::SameNonceAlreadyInQueue:
        BOOST_THROW_EXCEPTION( SameNonceAlreadyInQueue() );
    case ImportResult::AlreadyKnown:
        BOOST_THROW_EXCEPTION( PendingTransactionAlreadyExists() );
    case ImportResult::AlreadyInChain:
        BOOST_THROW_EXCEPTION( TransactionAlreadyInChain() );
    case ImportResult::InvalidNonce:
        BOOST_THROW_EXCEPTION( InvalidNonce() );
    case ImportResult::QueueIsFull:
        BOOST_THROW_EXCEPTION( TransactionQueueIsFull() );
    default:
        BOOST_THROW_EXCEPTION( UnknownTransactionValidationError() );
    }

    m_new_pending_transaction_watch.invoke( _t );

    // since the transaction was received fom the user, we broadcast it
    if ( _txOrigin == TransactionBroadcast::BroadcastToAll && m_skaleHost ) {
        m_skaleHost->pushToBroadcastQueue( _t );
    }

    return _t.sha3();
}

// TODO: remove try/catch, allow exceptions


ExecutionResult Client::call( Address const& _from, u256 _value, Address _dest, bytes const& _data,
    u256 _gasLimit, u256 _gasPrice,
#ifdef HISTORIC_STATE
    BlockNumber _blockNumber,
#endif
    bool _isCreation, FudgeFactor _ff ) {
    ExecutionResult ret;
    try {
        auto buildTransaction = [&]( u256 gasLimit, u256 gasPrice, u256 nonce ) {
            Transaction t = _isCreation ?
                                Transaction( _value, gasPrice, gasLimit, _data, nonce ) :
                                Transaction( _value, gasPrice, gasLimit, _dest, _data, nonce );
            t.forceSender( _from );
            t.forceChainId( chainParams().getChainId() );
#ifndef FAIR
            t.ignoreExternalGas();
#endif
            return t;
        };
#ifdef HISTORIC_STATE

        if ( _blockNumber < bc().number() ) {
            Block historicBlock = blockByNumber( _blockNumber );
            // historic state
            try {
                u256 nonce = historicBlock.mutableState().mutableHistoricState().getNonce( _from );
                // if the user did not specify transaction gas limit, we give transaction block gas
                // limit of gas
                u256 gasLimit = _gasLimit == Invalid256 ? historicBlock.gasLimit() : _gasLimit;
                u256 gasPrice = _gasPrice == Invalid256 ? gasBidPrice() : _gasPrice;
                Transaction t = buildTransaction( gasLimit, gasPrice, nonce );
                // if we are in a call, we add to the balance of the account
                // value needed for the call to guaranteed pass
                // geth does a similar thing, we need to check whether it is fully compatible with
                // geth
                historicBlock.mutableState().mutableHistoricState().addBalance(
                    _from, ( u256 )( t.gas() * t.gasPrice() + t.value() ) );
                ret = historicBlock.executeHistoricCall( bc().lastBlockHashes(), t, nullptr, 0 );
            } catch ( ... ) {
                cwarn << boost::current_exception_diagnostic_information();
                throw;
            }
            return ret;
        }
#endif

        Block temp = getReadOnlyLatestBlockCopy();

        u256 nonce = max< u256 >( temp.transactionsFrom( _from ), m_tq.maxNonce( _from ) );
        // if the user did not specify transaction gas limit, we give transaction block gas
        // limit of gas
        u256 gasLimit = _gasLimit == Invalid256 ? temp.gasLimit() : _gasLimit;
        u256 gasPrice = _gasPrice == Invalid256 ? gasBidPrice() : _gasPrice;
        Transaction t = buildTransaction( gasLimit, gasPrice, nonce );
        if ( _ff == FudgeFactor::Lenient )
            temp.mutableState().addBalance( _from, ( u256 )( t.gas() * t.gasPrice() + t.value() ) );
        ret = temp.execute( bc().lastBlockHashes(), t, skale::Permanence::Reverted );
    } catch ( InvalidNonce const& in ) {
        BOOST_LOG( m_loggerInfo ) << "exception in client call(1):"
                                  << boost::current_exception_diagnostic_information();
        throw std::runtime_error( "call with invalid nonce" );
    } catch ( ... ) {
        BOOST_LOG( m_loggerInfo ) << "exception in client call(2):"
                                  << boost::current_exception_diagnostic_information();
        throw;
    }
    return ret;
}


#ifdef HISTORIC_STATE

Json::Value Client::traceCall( Address const& _from, u256 _value, Address _to, bytes const& _data,
    u256 _gasLimit, u256 _gasPrice, BlockNumber _blockNumber,
    Json::Value const& _jsonTraceConfig ) {
    try {
        Block historicBlock = blockByNumber( _blockNumber );
        auto nonce = historicBlock.mutableState().mutableHistoricState().getNonce( _from );
        // if the user did not specify transaction gas limit, we give transaction block gas
        // limit of gas
        auto gasLimit = _gasLimit == Invalid256 ? historicBlock.gasLimit() : _gasLimit;

        Transaction t = createTransactionForCallOrTraceCall(
            _from, _value, _to, _data, gasLimit, _gasPrice, nonce );
        // record original t.from balance for trace and then give
        // lots of gas to it
        auto originalFromBalance = historicBlock.mutableState().balance( _from );
        historicBlock.mutableState().mutableHistoricState().addBalance(
            _from, ( u256 )( t.gas() * t.gasPrice() + t.value() ) );
        auto traceOptions = TraceOptions::make( _jsonTraceConfig );
        auto tracer =
            make_shared< AlethStandardTrace >( t, historicBlock.author(), traceOptions, true );
        tracer->setOriginalFromBalance( originalFromBalance );
        auto er = historicBlock.executeHistoricCall( bc().lastBlockHashes(), t, tracer, 0 );
        return tracer->getJSONResult();
    } catch ( ... ) {
        cwarn << boost::current_exception_diagnostic_information();
        throw;
    }
}


Transaction Client::createTransactionForCallOrTraceCall( const Address& _from, const u256& _value,
    const Address& _to, const bytes& _data, const u256& _gasLimit, const u256& _gasPrice,
    const u256& _nonce ) const {
    auto gasPrice = _gasPrice == Invalid256 ? gasBidPrice() : _gasPrice;
    Transaction t( _value, gasPrice, _gasLimit, _to, _data, _nonce );
    // if call or trace call request did not specify from address, zero address is used
    auto from = _from ? _from : ZeroAddress;
    t.forceSender( from );
    t.forceChainId( chainParams().getChainId() );
#ifndef FAIR
    // call and traceCall do not use PoW
    t.ignoreExternalGas();
#endif
    return t;
}


Json::Value Client::traceBlock( BlockNumber _blockNumber, Json::Value const& _jsonTraceConfig ) {
    try {
        Block previousBlock = blockByNumber( _blockNumber - 1 );
        Block historicBlock = blockByNumber( _blockNumber );

        Json::Value traces( Json::arrayValue );

        auto hash = ClientBase::hashFromNumber( _blockNumber );
        Transactions transactions = this->transactions( hash );

        auto traceOptions = TraceOptions::make( _jsonTraceConfig );

        // cache results for better performance
        string key = to_string( _blockNumber ) + traceOptions.toString();

        auto cachedResult = m_blockTraceCache.getIfExists( key );
        if ( cachedResult.has_value() ) {
            return std::any_cast< Json::Value >( cachedResult );
        }

        for ( unsigned k = 0; k < transactions.size(); k++ ) {
            Json::Value transactionLog( Json::objectValue );
            Transaction tx = transactions.at( k );
#ifdef BITE
            auto decryptedDataFromDb = decryptedTransactionData( tx.sha3() );
            if ( decryptedDataFromDb )
                tx.setDecryptedFields( std::make_shared< bytes >( decryptedDataFromDb.data() ),
                    std::make_shared< dev::Address >( decryptedDataFromDb.to() ) );
#endif
            auto hashString = toHexPrefixed( tx.sha3() );
            transactionLog["txHash"] = hashString;
#ifndef FAIR
            tx.checkOutExternalGas( chainParams(), bc().info().timestamp(), number() );
#endif
            auto tracer =
                std::make_shared< AlethStandardTrace >( tx, historicBlock.author(), traceOptions );
            auto executionResult =
                previousBlock.executeHistoricCall( bc().lastBlockHashes(), tx, tracer, k );
            auto result = tracer->getJSONResult();
            transactionLog["result"] = result;
            traces.append( transactionLog );
        }

        auto tracesSize = traces.toStyledString().size();
        m_blockTraceCache.put( key, traces, tracesSize );

        return traces;
    } catch ( std::exception& e ) {
        BOOST_THROW_EXCEPTION( std::runtime_error(
            "Could not trace block:" + to_string( _blockNumber ) + ":" + e.what() ) );
    }
}

#endif

uint64_t Client::getGroupIndexForBlockNumber( uint64_t _blockNumber ) const {
    if ( _blockNumber == 0 )
        return 0;

    auto nodeGroups = chainParams().getNodeGroups();

    uint64_t currentBlockTimestamp = blockInfo( hashFromNumber( _blockNumber ) ).timestamp();

    // always returns it != end() because current finish ts equals to uint64_t(-1)
    auto it = std::find_if( nodeGroups.begin(), nodeGroups.end(),
        [&currentBlockTimestamp](
            const dev::eth::NodeGroup& ng ) { return currentBlockTimestamp <= ng.finishTs; } );

    if ( it == nodeGroups.end() ) {
        BOOST_THROW_EXCEPTION(
            std::runtime_error( "Assertion failed: it == chainParams().sChain.nodeGroups.end()" ) );
    }

    if ( !GroupIndexInitPatch::isEnabledInWorkingBlock() ) {
        uint64_t previousBlockTimestamp =
            blockInfo( hashFromNumber( _blockNumber - 1 ) ).timestamp();
        if ( it != nodeGroups.begin() ) {
            auto prevIt = std::prev( it );
            if ( currentBlockTimestamp >= prevIt->finishTs &&
                 previousBlockTimestamp < prevIt->finishTs )
                it = prevIt;
        }
    }

    uint64_t groupIndex = std::distance( nodeGroups.begin(), it );

    return groupIndex;
}

void Client::initHistoricGroupIndex() {
    if ( number() == 0 ) {
        historicGroupIndex = 0;
        return;
    }

    historicGroupIndex = getGroupIndexForBlockNumber( number() );
}

#ifndef FAIR
uint64_t Client::getGroupIndexAfterBlocks( const std::vector< NodeGroup >& _nodeGroups,
    uint64_t _groupIndex, const std::vector< uint64_t >& _blockTimestamps ) {
    if ( _nodeGroups.empty() )
        return 0;

    // same as updateHistoricGroupIndex: at most one group per block
    uint64_t groupIndex = _groupIndex;
    for ( uint64_t blockTimestamp : _blockTimestamps ) {
        if ( groupIndex >= _nodeGroups.size() )
            break;
        if ( blockTimestamp >= _nodeGroups[groupIndex].finishTs )
            ++groupIndex;
    }

    if ( groupIndex >= _nodeGroups.size() ) {
        BOOST_THROW_EXCEPTION( std::runtime_error(
            "No current node group after block timestamp " +
            std::to_string( _blockTimestamps.empty() ? 0 : _blockTimestamps.back() ) ) );
    }
    return groupIndex;
}

void Client::updateHistoricGroupIndexOnStartup() {
    uint64_t latestBlockNumber = number();
    if ( latestBlockNumber == 0 )
        return;

    // replay the update done after each block over the last nodeGroups.size() blocks,
    // taking the index as up to date at the first of them
    auto nodeGroups = chainParams().getNodeGroups();
    uint64_t firstBlockNumber =
        latestBlockNumber - std::min< uint64_t >( latestBlockNumber, nodeGroups.size() );

    uint64_t groupIndex = 0;
    if ( firstBlockNumber > 0 ) {
        uint64_t firstBlockTimestamp = blockInfo( hashFromNumber( firstBlockNumber ) ).timestamp();
        groupIndex = std::count_if(
            nodeGroups.begin(), nodeGroups.end(), [firstBlockTimestamp]( const NodeGroup& _ng ) {
                return _ng.finishTs <= firstBlockTimestamp;
            } );
    }

    std::vector< uint64_t > blockTimestamps;
    for ( uint64_t blockNumber = firstBlockNumber + 1; blockNumber <= latestBlockNumber;
          ++blockNumber )
        blockTimestamps.push_back( blockInfo( hashFromNumber( blockNumber ) ).timestamp() );

    groupIndex = getGroupIndexAfterBlocks( nodeGroups, groupIndex, blockTimestamps );
    uint64_t previousGroupIndex = historicGroupIndex;
    if ( groupIndex != previousGroupIndex ) {
        BOOST_LOG( m_loggerInfo ) << "Startup group index changed from " << previousGroupIndex
                                  << " to " << groupIndex;
    }
    BOOST_LOG( m_loggerInfo ) << "Group index at startup is " << groupIndex << ", latest block "
                              << latestBlockNumber;
    historicGroupIndex = groupIndex;
}
#endif

bool Client::updateHistoricGroupIndex() {
    const auto& nodeGroups = chainParams().getNodeGroups();
    if ( historicGroupIndex >= nodeGroups.size() ) {
        BOOST_THROW_EXCEPTION( std::runtime_error(
            "Assertion failed: historicGroupIndex >= chainParams().sChain.nodeGroups.size())" ) );
    }
    uint64_t blockTs = blockInfo( hashFromNumber( number() ) ).timestamp();
    if ( blockTs >= nodeGroups.at( historicGroupIndex ).finishTs ) {
        BOOST_LOG( m_loggerInfo ) << "Updating historic group index to " << historicGroupIndex + 1;
        ++historicGroupIndex;
        return true;
    }
    return false;
}

// new block watch
unsigned Client::installNewBlockWatch(
    std::function< void( const unsigned&, const Block& ) >& fn ) {
    return m_new_block_watch.install( fn );
}
bool Client::uninstallNewBlockWatch( const unsigned& k ) {
    return m_new_block_watch.uninstall( k );
}

// new pending transation watch
unsigned Client::installNewPendingTransactionWatch(
    std::function< void( const unsigned&, const Transaction& ) >& fn ) {
    return m_new_pending_transaction_watch.install( fn );
}
bool Client::uninstallNewPendingTransactionWatch( const unsigned& k ) {
    return m_new_pending_transaction_watch.uninstall( k );
}

std::pair< uint64_t, uint64_t > Client::getBlocksDbUsage() const {
    uint64_t pieceUsageBytes = bc().pieceUsageBytes();
    fs::path blocksDbPath =
        m_dbPath / BlockChain::getChainDirName( chainParams() ) / fs::path( "blocks_and_extras" );
    return { dev::getDirSize( blocksDbPath ), pieceUsageBytes };
}

#ifndef FAIR
std::pair< uint64_t, uint64_t > Client::getStateDbUsage() const {
    uint64_t contractStorageUsed = m_state.storageUsedTotal().convert_to< uint64_t >();
    fs::path stateDbPath = m_dbPath / BlockChain::getChainDirName( chainParams() ) /
                           fs::path( toString( dev::eth::c_databaseVersion ) ) /
                           fs::path( "state" );
    return { dev::getDirSize( stateDbPath ), contractStorageUsed };
}
#else
uint64_t Client::getStateDbUsage() const {
    fs::path stateDbPath = m_dbPath / BlockChain::getChainDirName( chainParams() ) /
                           fs::path( toString( dev::eth::c_databaseVersion ) ) /
                           fs::path( "state" );
    return dev::getDirSize( stateDbPath );
}
#endif

#ifdef HISTORIC_STATE
uint64_t Client::getHistoricStateDbUsage() const {
    fs::path historicStateDbPath = m_dbPath / fs::path( "historic_state" ) /
                                   BlockChain::getChainDirName( chainParams() ) /
                                   fs::path( "state" );
    return dev::getDirSize( historicStateDbPath );
}

uint64_t Client::getHistoricRootsDbUsage() const {
    fs::path historicRootsDbPath = m_dbPath / fs::path( "historic_roots" ) /
                                   BlockChain::getChainDirName( chainParams() ) /
                                   fs::path( "state" );
    return dev::getDirSize( historicRootsDbPath );
}
#endif  // HISTORIC_STATE


#ifndef FAIR
uint64_t Client::submitOracleRequest(
    const string& _spec, string& _receipt, string& _errorMessage ) {
    assert( m_skaleHost );
    uint64_t status = -1;
    if ( m_skaleHost )
        status = m_skaleHost->submitOracleRequest( _spec, _receipt, _errorMessage );
    else
        throw runtime_error( "Instance of SkaleHost was not properly created." );
    return status;
}

uint64_t Client::checkOracleResult( const string& _receipt, string& _result ) {
    assert( m_skaleHost );
    uint64_t status = -1;
    if ( m_skaleHost )
        status = m_skaleHost->checkOracleResult( _receipt, _result );
    else
        throw runtime_error( "Instance of SkaleHost was not properly created." );
    return status;
}
#endif

const dev::h256 Client::empty_str_hash =
    dev::h256( "66687aadf862bd776c8fc18b8e9f8e20089714856ee233b3902a591d0d5f2925" );


#ifdef HISTORIC_STATE
u256 Client::historicStateBalanceAt( Address const& _a, BlockNumber _block ) const {
    auto block = blockByNumber( _block );

    auto aState = block.mutableState().mutableHistoricState();

    return aState.balance( _a );
}

u256 Client::historicStateCountAt( Address const& _a, BlockNumber _block ) const {
    return blockByNumber( _block ).mutableState().mutableHistoricState().getNonce( _a );
}

u256 Client::historicStateAt( Address const& _a, u256 const& _l, BlockNumber _block ) const {
    return blockByNumber( _block ).mutableState().mutableHistoricState().storage( _a, _l );
}

h256 Client::historicStateRootAt( Address const& _a, BlockNumber _block ) const {
    return blockByNumber( _block ).mutableState().mutableHistoricState().storageRoot( _a );
}

bytes Client::historicStateCodeAt( Address const& _a, BlockNumber _block ) const {
    return blockByNumber( _block ).mutableState().mutableHistoricState().code( _a );
}
#endif
