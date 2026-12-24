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
/** @date 2018
 */

#include <libdevcore/CommonJS.h>
#include <libdevcore/DBImpl.h>
#include <libdevcore/TransientDirectory.h>
#include <libethashseal/Ethash.h>
#include <libethashseal/GenesisInfo.h>
#include <libethereum/ChainParams.h>
#include <libethereum/ClientTest.h>
#include <libethereum/SchainPatch.h>
#include <libp2p/Network.h>
#include <libskale/SnapshotManager.h>
#include <libweb3jsonrpc/AccountHolder.h>
#include <libweb3jsonrpc/JsonHelper.h>
#include <test/tools/libtesteth/BtrfsTestFixture.h>
#include <test/tools/libtesteth/TestHelper.h>
#include <test/tools/libtesteth/TestOutputHelper.h>

using namespace std;
using namespace dev;
using namespace dev::eth;
using namespace dev::test;
using namespace dev::p2p;
namespace fs = boost::filesystem;

static size_t rand_port = ( srand( time( nullptr ) ), 1024 + rand() % 64000 );

class TestClientFixture : public TestOutputHelperFixture {
public:
    // _dbDir and _forceAction let a test reopen the database an earlier fixture left behind, as a
    // node restart does. _adjustParams changes the chain parameters before the client is created.
    TestClientFixture( const std::string& _config = "", fs::path const& _dbDir = fs::path(),
        WithExisting _forceAction = WithExisting::Kill,
        std::function< void( ChainParams& ) > const& _adjustParams = {} ) try {
        fs::path const dbDir = _dbDir.empty() ? fs::path( m_tmpDir.path() ) : _dbDir;
        std::shared_ptr< ChainParams > chainParams = std::make_shared< ChainParams >();
        if ( _config != "" ) {
            Json::Value ret;
            Json::Reader().parse( _config, ret );
#ifndef FAIR
            ret["skaleConfig"]["sChain"]["contractStorageLimit"] = 32000;
#endif
            Json::FastWriter fastWriter;
            std::string config = fastWriter.write( ret );
            chainParams->loadConfig( config );
        } else {
            chainParams->nodeInfo.port = chainParams->nodeInfo.port6 = rand_port;
            chainParams->sChain.nodes[0].port = chainParams->sChain.nodes[0].port6 = rand_port;
        }

        chainParams->sealEngineName = NoProof::name();
        chainParams->allowFutureBlocks = true;
        if ( _adjustParams )
            _adjustParams( *chainParams );

        string listenIP = "127.0.0.1";
        unsigned short listenPort = 30303;
        auto netPrefs = NetworkPreferences( listenIP, listenPort, false );
        netPrefs.discovery = false;
        netPrefs.pin = false;

        auto nodesState = contents( dbDir / fs::path( "network.rlp" ) );

        setenv( "DATA_DIR", dbDir.c_str(), 1 );
        m_ethereum.reset( new eth::ClientTest( chainParams, ( int ) chainParams->getNetworkId(),
            shared_ptr< GasPricer >(), NULL, dbDir, _forceAction ) );

        m_ethereum->setAuthor( coinbase.address() );

        std::promise< void > block_promise;
        auto importHandler = m_ethereum->setOnBlockImport(
            [&block_promise]( BlockHeader const& ) { block_promise.set_value(); } );

        m_ethereum->injectSkaleHost();
#ifdef BITE
        dev::eth::g_skaleHost = m_ethereum->skaleHost();
#endif
        m_ethereum->startWorking();

        block_promise.get_future().wait();

        accountHolder.reset( new FixedAccountHolder( [&]() { return m_ethereum.get(); }, {} ) );
        accountHolder->setAccounts( { coinbase } );
    } catch ( const std::exception& ex ) {
        clog( VerbosityError, "TestClientFixture" )
            << "CRITICAL " << dev::nested_exception_what( ex );
        throw;
    } catch ( ... ) {
        clog( VerbosityError, "TestClientFixture" ) << "CRITICAL unknown error";
        throw;
    }

    dev::eth::Client* ethereum() { return m_ethereum.get(); }
    dev::KeyPair coinbase{ KeyPair::create() };

    bool importTransactionAndGetStatus( const Json::Value& json ) {
        try {
            {  // block
                Json::FastWriter fastWriter;
                std::string s = fastWriter.write( json );
                nlohmann::json jo = nlohmann::json::parse( s );
                clog( VerbosityInfo, "TestClientFixture::getTransactionStatus()" )
                    << "Will compute status of transaction: " + jo.dump() + " ...";
            }  // block
            Transaction tx = tx_from_json( json );
            auto txHash = m_ethereum->importTransaction( tx );
            clog( VerbosityInfo, "TestClientFixture::getTransactionStatus()" )
                << "Mining transaction...";
            dev::eth::mineTransaction( *( m_ethereum ), 1 );
            sleep( 1 );
            clog( VerbosityInfo, "TestClientFixture::getTransactionStatus()" )
                << "Getting transaction receipt...";
            Json::Value receipt = toJson( m_ethereum->localisedTransactionReceipt( txHash ) );
            {  // block
                Json::FastWriter fastWriter;
                std::string s = fastWriter.write( receipt );
                nlohmann::json jo = nlohmann::json::parse( s );
                clog( VerbosityInfo, "TestClientFixture::getTransactionStatus()" )
                    << "Got transaction receipt: " + jo.dump() + " ...";
            }  // block
            bool bStatusFlag = ( receipt["status"] == "0x1" ) ? true : false;
            if ( bStatusFlag )
                clog( VerbosityInfo, "TestClientFixture::getTransactionStatus()" )
                    << "SUCCESS: Got positive transaction status";
            else
                cerr << "TestClientFixture::getTransactionStatus() ERROR:" << receipt["status"]
                     << '\n';
            return bStatusFlag;
        } catch ( std::exception& ex ) {
            cerr << "TestClientFixture::getTransactionStatus() ERROR:" << ex.what() << '\n';
            return false;
        } catch ( ... ) {
            cerr << "TestClientFixture::getTransactionStatus() Unknown exception" << '\n';
            return false;
        }
    }

    Transaction tx_from_json( const Json::Value& json ) {
        TransactionSkeleton ts = toTransactionSkeleton( json );
        ts = m_ethereum->populateTransactionWithDefaults( ts );
        pair< bool, Secret > ar = accountHolder->authenticate( ts );
        return Transaction( ts, ar.second );
    }

    ~TestClientFixture() {
#ifdef FAIR
        const auto deadline = chrono::steady_clock::now() + chrono::seconds( 10 );
        while ( m_ethereum->skaleHost()->ignoreNewBlocksEnabled() &&
                chrono::steady_clock::now() < deadline ) {
            usleep( 10 );
        }
        if ( m_ethereum->skaleHost()->isConsesusUpdateHappened() )
            m_ethereum->skaleHost()->handleConsensusUpdate();
        accountHolder.reset();
        if ( g_skaleHost )
            g_skaleHost.reset();
        m_ethereum.reset();
#else
#ifdef BITE
        if ( g_skaleHost )
            g_skaleHost.reset();
#endif   // BITE
#endif   // FAIR
    }

private:
    TransientDirectory m_tmpDir;
    std::unique_ptr< dev::eth::Client > m_ethereum;
    std::unique_ptr< FixedAccountHolder > accountHolder;
};

class TestClientSnapshotsFixture : public TestOutputHelperFixture {
public:
    TestClientSnapshotsFixture( const std::string& _config ) try
        : btrfsMount( dev::test::BtrfsTestMount::externalMountPath( m_tmpDir.path() ) ) {
        chainParams = std::make_shared< ChainParams >();

        Json::Value ret;
        Json::Reader().parse( _config, ret );
#ifndef FAIR
        ret["skaleConfig"]["sChain"]["contractStorageLimit"] = 32000;
#endif
        Json::FastWriter fastWriter;
        std::string config = fastWriter.write( ret );
        chainParams->loadConfig( config );

        auto nodesState = contents( m_tmpDir.path() / fs::path( "network.rlp" ) );

        //        bool testingMode = true;
        //        m_web3.reset( new dev::WebThreeDirect( WebThreeDirect::composeClientVersion( "eth"
        //        ), dir,
        //            dir, chainParams, WithExisting::Kill, {"eth"}, testingMode ) );
        std::shared_ptr< SnapshotManager > mgr;
        mgr.reset( new SnapshotManager( chainParams, m_tmpDir.path() ) );
        // boost::filesystem::create_directory(
        //     m_tmpDir.path() / "vol1" / "12041" );
        // boost::filesystem::create_directory(
        //     m_tmpDir.path() / "vol1" / "12041" / "state" );
        // std::unique_ptr< dev::db::DatabaseFace > db_state( new dev::db::LevelDB( m_tmpDir.path()
        // / "vol1" / "12041" / "state" ) ); boost::filesystem::create_directory(
        //     m_tmpDir.path() / "vol1" / "blocks_and_extras" );
        // std::unique_ptr< dev::db::DatabaseFace > db_blocks_and_extras( new dev::db::LevelDB(
        // m_tmpDir.path() / "vol1" / "12041" / "blocks_and_extras" ) );

        setenv( "DATA_DIR", m_tmpDir.path().c_str(), 1 );
        m_ethereum.reset( new eth::ClientTest( chainParams, ( int ) chainParams->getNetworkId(),
            shared_ptr< GasPricer >(), mgr, m_tmpDir.path(), WithExisting::Kill ) );

        // wait for 1st block - because it's always empty
        std::promise< void > block_promise;
        auto importHandler = m_ethereum->setOnBlockImport(
            [&block_promise]( BlockHeader const& ) { block_promise.set_value(); } );

        m_ethereum->injectSkaleHost();
#ifdef BITE
        dev::eth::g_skaleHost = m_ethereum->skaleHost();
#endif
        m_ethereum->startWorking();

        block_promise.get_future().wait();

        m_ethereum->setAuthor( coinbase.address() );

    } catch ( const std::exception& ex ) {
        clog( VerbosityError, "TestClientSnapshotsFixture" )
            << "CRITICAL " << dev::nested_exception_what( ex );
        throw;
    } catch ( ... ) {
        clog( VerbosityError, "TestClientSnapshotsFixture" ) << "CRITICAL unknown error";
        throw;
    }

    dev::eth::Client* ethereum() { return m_ethereum.get(); }

    fs::path getTmpDataDir() { return m_tmpDir.path(); }

    ~TestClientSnapshotsFixture() {
#ifdef BITE
        if ( dev::eth::g_skaleHost )
            dev::eth::g_skaleHost.reset();
#endif
        m_ethereum.reset( 0 );
    }

private:
    TransientDirectory m_tmpDir;
    dev::test::BtrfsTestMount btrfsMount;
    std::shared_ptr< ChainParams > chainParams;
    std::unique_ptr< dev::eth::Client > m_ethereum;
    dev::KeyPair coinbase{ KeyPair::create() };
};

// genesis config string from solidity
static std::string const c_configString = R"(
{
    "sealEngine": "NoProof",
    "params": {
        "accountStartNonce": "0x00",
        "maximumExtraDataSize": "0x1000000",
        "blockReward": "0x",
        "allowFutureBlocks": true,
        "homesteadForkBlock": "0x00",
        "EIP150ForkBlock": "0x00",
        "EIP158ForkBlock": "0x00",
        "byzantiumForkBlock": "0x00",
        "constantinopleForkBlock": "0x00",
        "constantinopleFixForkBlock": "0x00",
        "istanbulForkBlock": "0x00"
    },
    "genesis": {
        "nonce": "0x0000000000000042",
        "author": "0000000000000010000000000000000000000000",
        "timestamp": "0x00",
        "extraData": "0x",
        "gasLimit": "0x1000000000000",
        "difficulty": "0x020000",
        "mixHash": "0x0000000000000000000000000000000000000000000000000000000000000000"
    },
    "accounts": {
        "0000000000000000000000000000000000000001": { "wei": "1", "precompiled": { "name": "ecrecover", "linear": { "base": 3000, "word": 0 } } },
        "0000000000000000000000000000000000000002": { "wei": "1", "precompiled": { "name": "sha256", "linear": { "base": 60, "word": 12 } } },
        "0000000000000000000000000000000000000003": { "wei": "1", "precompiled": { "name": "ripemd160", "linear": { "base": 600, "word": 120 } } },
        "0000000000000000000000000000000000000004": { "wei": "1", "precompiled": { "name": "identity", "linear": { "base": 15, "word": 3 } } },
        "0000000000000000000000000000000000000005": { "wei": "1", "precompiled": { "name": "modexp" } },
        "0000000000000000000000000000000000000006": { "wei": "1", "precompiled": { "name": "alt_bn128_G1_add", "linear": { "base": 500, "word": 0 } } },
        "0000000000000000000000000000000000000007": { "wei": "1", "precompiled": { "name": "alt_bn128_G1_mul", "linear": { "base": 40000, "word": 0 } } },
        "0000000000000000000000000000000000000008": { "wei": "1", "precompiled": { "name": "alt_bn128_pairing_product" } }
    }
}
)";

#ifndef FAIR
static std::string const c_genesisInfoSkaleTest = std::string() +
                                                  R"E(
{
    "sealEngine": "Ethash",
    "params": {
        "accountStartNonce": "0x00",
        "homesteadForkBlock": "0x00",
        "EIP150ForkBlock": "0x00",
        "EIP158ForkBlock": "0x00",
        "byzantiumForkBlock": "0x00",
        "constantinopleForkBlock": "0x00",
        "constantinopleFixForkBlock": "0x00",
        "istanbulForkBlock": "0x00",
        "networkID" : "12313219",
        "chainID": "0x01",
        "maximumExtraDataSize": "0x20",
        "tieBreakingGas": false,
        "minGasLimit": "0x1388",
        "maxGasLimit": "7fffffffffffffff",
        "gasLimitBoundDivisor": "0x0400",
        "minimumDifficulty": "0x020000",
        "difficultyBoundDivisor": "0x0800",
        "durationLimit": "0x0d",
        "blockReward": "0x4563918244F40000",
        "skaleDisableChainIdCheck": true
    },
    "genesis": {
        "nonce": "0x0000000000000042",
        "difficulty": "0x020000",
        "mixHash": "0x0000000000000000000000000000000000000000000000000000000000000000",
        "author": "0x0000000000000000000000000000000000000000",
        "timestamp": "0x00",
        "parentHash": "0x0000000000000000000000000000000000000000000000000000000000000000",
        "extraData": "0x11bbe8db4e347b4e8c937c1c8370e4b5ed33adb3db69cbdb7a38e1e50b1b82fa",
        "gasLimit": "0x47E7C4"
    },
   "skaleConfig": {
    "nodeInfo": {
      "nodeName": "Node1",
      "nodeID": 1112,
      "bindIP": "127.0.0.1",
      "basePort": )E" + std::to_string( rand_port ) +
                                                  R"E(,
      "logLevel": "trace",
      "logLevelProposal": "trace",
      "testSignatures": true
    },
    "sChain": {
        "schainName": "TestChain",
        "schainID": 1,
        "contractStorageLimit": 32000,
        "emptyBlockIntervalMs": -1,
        "correctForkInPowPatchTimestamp": 1,
        "nodes": [
          { "nodeID": 1112, "ip": "127.0.0.1", "owner": "0x0E7d7F1D34a502bD609542576941C3FCc087c588", "basePort": )E" +
                                                  std::to_string( rand_port ) +
                                                  R"E(, "schainIndex" : 1, "publicKey": "0xfa"}
        ]
    }
  },
    "accounts": {
        "0000000000000000000000000000000000000001": { "precompiled": { "name": "ecrecover", "linear": { "base": 3000, "word": 0 } } },
        "0000000000000000000000000000000000000002": { "precompiled": { "name": "sha256", "linear": { "base": 60, "word": 12 } } },
        "0000000000000000000000000000000000000003": { "precompiled": { "name": "ripemd160", "linear": { "base": 600, "word": 120 } } },
        "0000000000000000000000000000000000000004": { "precompiled": { "name": "identity", "linear": { "base": 15, "word": 3 } } },
        "0000000000000000000000000000000000000005": { "precompiled": { "name": "modexp", "startingBlock" : "0x2dc6c0" } },
        "0000000000000000000000000000000000000006": { "precompiled": { "name": "alt_bn128_G1_add", "startingBlock" : "0x2dc6c0", "linear": { "base": 500, "word": 0 } } },
        "0000000000000000000000000000000000000007": { "precompiled": { "name": "alt_bn128_G1_mul", "startingBlock" : "0x2dc6c0", "linear": { "base": 40000, "word": 0 } } },
        "0000000000000000000000000000000000000008": { "precompiled": { "name": "alt_bn128_pairing_product", "startingBlock" : "0x2dc6c0" } },
        "0xca4409573a5129a72edf85d6c51e26760fc9c903": { "balance": "100000000000000000000000" },
        "0xD2001300000000000000000000000000000000D2": { "balance": "0", "nonce": "0", "storage": {}, "code":"0x6080604052348015600f57600080fd5b506004361060325760003560e01c8063815b8ab41460375780638273f754146062575b600080fd5b606060048036036020811015604b57600080fd5b8101908080359060200190929190505050606a565b005b60686081565b005b60005a90505b815a82031015607d576070565b5050565b60005a9050609660028281609157fe5b04606a565b5056fea165627a7a72305820f5fb5a65e97cbda96c32b3a2e1497cd6b7989179b5dc29e9875bcbea5a96c4520029"},
        "0xD2001300000000000000000000000000000000D4": { "balance": "0", "nonce": "0", "storage": {}, "code":"0x608060405234801561001057600080fd5b506004361061004c5760003560e01c80632098776714610051578063b8bd717f1461007f578063d37165fa146100ad578063fdde8d66146100db575b600080fd5b61007d6004803603602081101561006757600080fd5b8101908080359060200190929190505050610109565b005b6100ab6004803603602081101561009557600080fd5b8101908080359060200190929190505050610136565b005b6100d9600480360360208110156100c357600080fd5b8101908080359060200190929190505050610170565b005b610107600480360360208110156100f157600080fd5b8101908080359060200190929190505050610191565b005b60005a90505b815a8203101561011e5761010f565b600080fd5b815a8203101561013257610123565b5050565b60005a90505b815a8203101561014b5761013c565b600060011461015957600080fd5b5a90505b815a8203101561016c5761015d565b5050565b60005a9050600081830390505b805a8303101561018c5761017d565b505050565b60005a90505b815a820310156101a657610197565b60016101b157600080fd5b5a90505b815a820310156101c4576101b5565b505056fea264697066735822122089b72532621e7d1849e444ee6efaad4fb8771258e6f79755083dce434e5ac94c64736f6c63430006000033"},
        "0xd40B3c51D0ECED279b1697DbdF45d4D19b872164": { "balance": "0", "nonce": "0", "storage": {}, "code":"0x6080604052348015600f57600080fd5b506004361060325760003560e01c80636057361d146037578063b05784b8146062575b600080fd5b606060048036036020811015604b57600080fd5b8101908080359060200190929190505050607e565b005b60686088565b6040518082815260200191505060405180910390f35b8060008190555050565b6000805490509056fea2646970667358221220e5ff9593bfa9540a34cad5ecbe137dcafcfe1f93e3c4832610438d6f0ece37db64736f6c63430006060033"},
        "0xD2001300000000000000000000000000000000D3": { "balance": "0", "nonce": "0", "storage": {}, "code":"0x608060405234801561001057600080fd5b50600436106100365760003560e01c8063ee919d501461003b578063f0fdf83414610069575b600080fd5b6100676004803603602081101561005157600080fd5b81019080803590602001909291905050506100af565b005b6100956004803603602081101561007f57600080fd5b8101908080359060200190929190505050610108565b604051808215151515815260200191505060405180910390f35b600160008083815260200190815260200160002060006101000a81548160ff021916908315150217905550600080600083815260200190815260200160002060006101000a81548160ff02191690831515021790555050565b60006020528060005260406000206000915054906101000a900460ff168156fea2646970667358221220cf479cb746c4b897c88be4ad8e2612a14e27478f91928c49619c98da374a3bf864736f6c63430006000033"},
        "0xD40b89C063a23eb85d739f6fA9B14341838eeB2b": { "balance": "0", "nonce": "0", "storage": {"0x101e368776582e57ab3d116ffe2517c0a585cd5b23174b01e275c2d8329c3d83": "0x0000000000000000000000000000000000000000000000000000000000000001"}, "code":"0x608060405234801561001057600080fd5b506004361061004c5760003560e01c80634df7e3d014610051578063d82cf7901461006f578063ee919d501461009d578063f0fdf834146100cb575b600080fd5b610059610111565b6040518082815260200191505060405180910390f35b61009b6004803603602081101561008557600080fd5b8101908080359060200190929190505050610117565b005b6100c9600480360360208110156100b357600080fd5b810190808035906020019092919050505061017d565b005b6100f7600480360360208110156100e157600080fd5b81019080803590602001909291905050506101ab565b604051808215151515815260200191505060405180910390f35b60015481565b60008082815260200190815260200160002060009054906101000a900460ff16151560011515141561017a57600080600083815260200190815260200160002060006101000a81548160ff02191690831515021790555060018054016001819055505b50565b600160008083815260200190815260200160002060006101000a81548160ff02191690831515021790555050565b60006020528060005260406000206000915054906101000a900460ff168156fea264697066735822122000af6f9a0d5c9b8b642648557291c9eb0f9732d60094cf75e14bb192abd97bcc64736f6c63430006000033"}
    }
}
)E";
#else
static std::string const c_genesisInfoSkaleTest =
    std::string() +
    R"E(
{
    "sealEngine": "Ethash",
    "params": {
        "accountStartNonce": "0x00",
        "homesteadForkBlock": "0x00",
        "EIP150ForkBlock": "0x00",
        "EIP158ForkBlock": "0x00",
        "byzantiumForkBlock": "0x00",
        "constantinopleForkBlock": "0x00",
        "constantinopleFixForkBlock": "0x00",
        "istanbulForkBlock": "0x00",
        "networkID" : "12313219",
        "chainID": "0x01",
        "maximumExtraDataSize": "0x20",
        "tieBreakingGas": false,
        "minGasLimit": "0x1388",
        "maxGasLimit": "7fffffffffffffff",
        "gasLimitBoundDivisor": "0x0400",
        "minimumDifficulty": "0x020000",
        "difficultyBoundDivisor": "0x0800",
        "durationLimit": "0x0d",
        "blockReward": "0x4563918244F40000",
        "skaleDisableChainIdCheck": true
    },
    "genesis": {
        "nonce": "0x0000000000000042",
        "difficulty": "0x020000",
        "mixHash": "0x0000000000000000000000000000000000000000000000000000000000000000",
        "author": "0x0000000000000000000000000000000000000000",
        "timestamp": "0x00",
        "parentHash": "0x0000000000000000000000000000000000000000000000000000000000000000",
        "extraData": "0x11bbe8db4e347b4e8c937c1c8370e4b5ed33adb3db69cbdb7a38e1e50b1b82fa",
        "gasLimit": "0x47E7C4"
    },
   "skaleConfig": {
    "nodeInfo": {
      "nodeName": "Node1",
      "nodeID": 1112,
      "bindIP": "127.0.0.1",
      "basePort": )E" +
    std::to_string( rand_port ) +
    R"E(,
      "logLevel": "trace",
      "logLevelProposal": "trace",
      "testSignatures": true
    },
    "sChain": {
        "schainName": "TestChain",
        "schainID": 1,
        "emptyBlockIntervalMs": -1,
        "nodeGroups": {
            "0": {
                "nodes": {
                    "8": [
                        1,
                        8,
                        "0xf925c203a30ec6cad5a263db3efab7ed4c1fd74c8688167e10a5a22e15ab5018d8553df0ac54ea105a3d21845e5660bc3d4e7c82e7af1daa3baad393b1521467"
                    ]
                },
                "finish_ts": null,
                "bls_public_key": {
                    "blsPublicKey0": "15959969554621958245201075983340071881770733084910870228938077786643587385029",
                    "blsPublicKey1": "7970122607051572307517094692346020360016825923464107614135327251488152616550",
                    "blsPublicKey2": "3371162264373897025322009434717052197952692496405149486989861571246537813591",
                    "blsPublicKey3": "13678625751515504401110635369790787716744686498431213713911601759809559919693"
                }
            },
            "1": {
                "nodes": {
                    "8": [
                        1,
                        8,
                        "0xf925c203a30ec6cad5a263db3efab7ed4c1fd74c8688167e10a5a22e15ab5018d8553df0ac54ea105a3d21845e5660bc3d4e7c82e7af1daa3baad393b1521467"
                    ]
                },
                "finish_ts": null,
                "bls_public_key": {
                    "blsPublicKey0": "3842742177969966091367527274107524613106077736353521259727282251005583743182",
                    "blsPublicKey1": "3497912824016228906558906422247670474553186446469877598411863912329082553081",
                    "blsPublicKey2": "8173996886448941320370434854289578123609627835954133538412363037981850950343",
                    "blsPublicKey3": "20979370720689475348670582375026949105497642726992863932315517524004804784155"
                }
            }
        },
        "nodes": {
            "1": {
                "group": [
              { "nodeID": 1112, "owner": "0x0E7d7F1D34a502bD609542576941C3FCc087c588", "ip": "127.0.0.1", "basePort": )E" +
    std::to_string( rand_port ) +
    R"E(, "ip6": "::1", "basePort6": 1231, "schainIndex" : 1, "publicKey" : "0xfa"}
                ]
            },
            "2": {
                "group": [
              { "nodeID": 1112, "owner": "0x0E7d7F1D34a502bD609542576941C3FCc087c588", "ip": "127.0.0.1", "basePort": )E" +
    std::to_string( rand_port ) +
    R"E(, "ip6": "::1", "basePort6": 1231, "schainIndex" : 1, "publicKey" : "0xfa"}
                ]
            }
        }
    }
  },
    "accounts": {
        "0000000000000000000000000000000000000001": { "precompiled": { "name": "ecrecover", "linear": { "base": 3000, "word": 0 } } },
        "0000000000000000000000000000000000000002": { "precompiled": { "name": "sha256", "linear": { "base": 60, "word": 12 } } },
        "0000000000000000000000000000000000000003": { "precompiled": { "name": "ripemd160", "linear": { "base": 600, "word": 120 } } },
        "0000000000000000000000000000000000000004": { "precompiled": { "name": "identity", "linear": { "base": 15, "word": 3 } } },
        "0000000000000000000000000000000000000005": { "precompiled": { "name": "modexp", "startingBlock" : "0x2dc6c0" } },
        "0000000000000000000000000000000000000006": { "precompiled": { "name": "alt_bn128_G1_add", "startingBlock" : "0x2dc6c0", "linear": { "base": 500, "word": 0 } } },
        "0000000000000000000000000000000000000007": { "precompiled": { "name": "alt_bn128_G1_mul", "startingBlock" : "0x2dc6c0", "linear": { "base": 40000, "word": 0 } } },
        "0000000000000000000000000000000000000008": { "precompiled": { "name": "alt_bn128_pairing_product", "startingBlock" : "0x2dc6c0" } },
        "0xca4409573a5129a72edf85d6c51e26760fc9c903": { "balance": "100000000000000000000000" },
        "0xD2001300000000000000000000000000000000D2": { "balance": "0", "nonce": "0", "storage": {}, "code":"0x6080604052348015600f57600080fd5b506004361060325760003560e01c8063815b8ab41460375780638273f754146062575b600080fd5b606060048036036020811015604b57600080fd5b8101908080359060200190929190505050606a565b005b60686081565b005b60005a90505b815a82031015607d576070565b5050565b60005a9050609660028281609157fe5b04606a565b5056fea165627a7a72305820f5fb5a65e97cbda96c32b3a2e1497cd6b7989179b5dc29e9875bcbea5a96c4520029"},
        "0xD2001300000000000000000000000000000000D4": { "balance": "0", "nonce": "0", "storage": {}, "code":"0x608060405234801561001057600080fd5b506004361061004c5760003560e01c80632098776714610051578063b8bd717f1461007f578063d37165fa146100ad578063fdde8d66146100db575b600080fd5b61007d6004803603602081101561006757600080fd5b8101908080359060200190929190505050610109565b005b6100ab6004803603602081101561009557600080fd5b8101908080359060200190929190505050610136565b005b6100d9600480360360208110156100c357600080fd5b8101908080359060200190929190505050610170565b005b610107600480360360208110156100f157600080fd5b8101908080359060200190929190505050610191565b005b60005a90505b815a8203101561011e5761010f565b600080fd5b815a8203101561013257610123565b5050565b60005a90505b815a8203101561014b5761013c565b600060011461015957600080fd5b5a90505b815a8203101561016c5761015d565b5050565b60005a9050600081830390505b805a8303101561018c5761017d565b505050565b60005a90505b815a820310156101a657610197565b60016101b157600080fd5b5a90505b815a820310156101c4576101b5565b505056fea264697066735822122089b72532621e7d1849e444ee6efaad4fb8771258e6f79755083dce434e5ac94c64736f6c63430006000033"},
        "0xd40B3c51D0ECED279b1697DbdF45d4D19b872164": { "balance": "0", "nonce": "0", "storage": {}, "code":"0x6080604052348015600f57600080fd5b506004361060325760003560e01c80636057361d146037578063b05784b8146062575b600080fd5b606060048036036020811015604b57600080fd5b8101908080359060200190929190505050607e565b005b60686088565b6040518082815260200191505060405180910390f35b8060008190555050565b6000805490509056fea2646970667358221220e5ff9593bfa9540a34cad5ecbe137dcafcfe1f93e3c4832610438d6f0ece37db64736f6c63430006060033"},
        "0xD2001300000000000000000000000000000000D3": { "balance": "0", "nonce": "0", "storage": {}, "code":"0x608060405234801561001057600080fd5b50600436106100365760003560e01c8063ee919d501461003b578063f0fdf83414610069575b600080fd5b6100676004803603602081101561005157600080fd5b81019080803590602001909291905050506100af565b005b6100956004803603602081101561007f57600080fd5b8101908080359060200190929190505050610108565b604051808215151515815260200191505060405180910390f35b600160008083815260200190815260200160002060006101000a81548160ff021916908315150217905550600080600083815260200190815260200160002060006101000a81548160ff02191690831515021790555050565b60006020528060005260406000206000915054906101000a900460ff168156fea2646970667358221220cf479cb746c4b897c88be4ad8e2612a14e27478f91928c49619c98da374a3bf864736f6c63430006000033"},
        "0xD40b89C063a23eb85d739f6fA9B14341838eeB2b": { "balance": "0", "nonce": "0", "storage": {"0x101e368776582e57ab3d116ffe2517c0a585cd5b23174b01e275c2d8329c3d83": "0x0000000000000000000000000000000000000000000000000000000000000001"}, "code":"0x608060405234801561001057600080fd5b506004361061004c5760003560e01c80634df7e3d014610051578063d82cf7901461006f578063ee919d501461009d578063f0fdf834146100cb575b600080fd5b610059610111565b6040518082815260200191505060405180910390f35b61009b6004803603602081101561008557600080fd5b8101908080359060200190929190505050610117565b005b6100c9600480360360208110156100b357600080fd5b810190808035906020019092919050505061017d565b005b6100f7600480360360208110156100e157600080fd5b81019080803590602001909291905050506101ab565b604051808215151515815260200191505060405180910390f35b60015481565b60008082815260200190815260200160002060009054906101000a900460ff16151560011515141561017a57600080600083815260200190815260200160002060006101000a81548160ff02191690831515021790555060018054016001819055505b50565b600160008083815260200190815260200160002060006101000a81548160ff02191690831515021790555050565b60006020528060005260406000206000915054906101000a900460ff168156fea264697066735822122000af6f9a0d5c9b8b642648557291c9eb0f9732d60094cf75e14bb192abd97bcc64736f6c63430006000033"}
    }
}
)E";
#endif


BOOST_AUTO_TEST_SUITE( EstimateGas )

BOOST_AUTO_TEST_CASE( transactionWithData ) {
    TestClientFixture fixture( c_genesisInfoSkaleTest );
    ClientTest* testClient = asClientTest( fixture.ethereum() );
    dev::eth::simulateMining( *( fixture.ethereum() ), 10 );

    Address addr( "0xca4409573a5129a72edf85d6c51e26760fc9c903" );

    bytes data = jsToBytes( "0x11223344556600770000" );

    while ( !CorrectForkInPowPatch::isEnabledInWorkingBlock() )
        usleep( 100 );
    u256 estimate =
        testClient->estimateGas( addr, 0, addr, data, 10000000, 1000000, GasEstimationCallback() )
            .first;
    BOOST_CHECK_EQUAL( estimate, u256( 21000 + 7 * 16 + 3 * 4 ) );
}

BOOST_AUTO_TEST_CASE( constantConsumption ) {
    TestClientFixture fixture( c_genesisInfoSkaleTest );
    ClientTest* testClient = asClientTest( fixture.ethereum() );

    dev::eth::simulateMining( *( fixture.ethereum() ), 10 );

    //    This contract is predeployed on SKALE test network
    //    on address 0xD2001300000000000000000000000000000000D2

    //    pragma solidity ^0.5.3;


    //    contract GasEstimate {
    //        function spendHalfOfGas() external view {
    //            uint initialGas = gasleft();
    //            spendGas(initialGas / 2);
    //        }

    //        function spendGas(uint amount) public view {
    //            uint initialGas = gasleft();
    //            while (initialGas - gasleft() < amount) {}
    //        }
    //    }

    Address from( "0xca4409573a5129a72edf85d6c51e26760fc9c903" );
    Address contractAddress( "0xD2001300000000000000000000000000000000D2" );

    // data to call method spendGas(50000)
    bytes data =
        jsToBytes( "0x815b8ab4000000000000000000000000000000000000000000000000000000000000c350" );

    while ( !CorrectForkInPowPatch::isEnabledInWorkingBlock() )
        usleep( 100 );

    u256 estimate = testClient
                        ->estimateGas( from, 0, contractAddress, data, 10000000, 1000000,
                            GasEstimationCallback() )
                        .first;

    // 71488 checked in reall call under Istanbul fork
    BOOST_CHECK_EQUAL( estimate, u256( 71488 ) );
}

BOOST_AUTO_TEST_CASE( linearConsumption ) {
    TestClientFixture fixture( c_genesisInfoSkaleTest );
    ClientTest* testClient = asClientTest( fixture.ethereum() );

    dev::eth::simulateMining( *( fixture.ethereum() ), 10 );

    //    This contract is predeployed on SKALE test network
    //    on address 0xD2001300000000000000000000000000000000D2

    //    pragma solidity ^0.5.3;


    //    contract GasEstimate {
    //        function spendHalfOfGas() external view {
    //            uint initialGas = gasleft();
    //            spendGas(initialGas / 2);
    //        }

    //        function spendGas(uint amount) public view {
    //            uint initialGas = gasleft();
    //            while (initialGas - gasleft() < amount) {}
    //        }
    //    }

    Address from( "0xca4409573a5129a72edf85d6c51e26760fc9c903" );
    Address contractAddress( "0xD2001300000000000000000000000000000000D2" );

    // data to call method spendHalfOfGas()
    bytes data = jsToBytes( "0x8273f754" );

    while ( !CorrectForkInPowPatch::isEnabledInWorkingBlock() )
        usleep( 100 );

    u256 estimate = testClient
                        ->estimateGas( from, 0, contractAddress, data, 10000000, 1000000,
                            GasEstimationCallback() )
                        .first;

    BOOST_CHECK_EQUAL( estimate, u256( 2366934 ) );
}

BOOST_AUTO_TEST_CASE( exceedsGasLimit ) {
    TestClientFixture fixture( c_genesisInfoSkaleTest );
    ClientTest* testClient = asClientTest( fixture.ethereum() );

    dev::eth::simulateMining( *( fixture.ethereum() ), 10 );

    //    This contract is predeployed on SKALE test network
    //    on address 0xD2001300000000000000000000000000000000D2

    //    pragma solidity ^0.5.3;


    //    contract GasEstimate {
    //        function spendHalfOfGas() external view {
    //            uint initialGas = gasleft();
    //            spendGas(initialGas / 2);
    //        }

    //        function spendGas(uint amount) public view {
    //            uint initialGas = gasleft();
    //            while (initialGas - gasleft() < amount) {}
    //        }
    //    }

    Address from( "0xca4409573a5129a72edf85d6c51e26760fc9c903" );
    Address contractAddress( "0xD2001300000000000000000000000000000000D2" );

    // data to call method spendGas(50000)
    bytes data =
        jsToBytes( "0x815b8ab4000000000000000000000000000000000000000000000000000000000000c350" );

    int64_t maxGas = 50000;

    while ( !CorrectForkInPowPatch::isEnabledInWorkingBlock() )
        usleep( 100 );

    u256 estimate = testClient
                        ->estimateGas( from, 0, contractAddress, data, maxGas, 1000000,
                            GasEstimationCallback() )
                        .first;

    BOOST_CHECK_EQUAL( estimate, u256( maxGas ) );
}

BOOST_AUTO_TEST_CASE( runsInterference ) {
    TestClientFixture fixture( c_genesisInfoSkaleTest );
    ClientTest* testClient = asClientTest( fixture.ethereum() );

    dev::eth::simulateMining( *( fixture.ethereum() ), 10 );

    //    This contract is listed in c_genesisInfoSkaleTest, address:
    //    0xd40B3c51D0ECED279b1697DbdF45d4D19b872164

    //    pragma solidity >=0.4.22 <0.7.0;
    //    contract Storage {
    //        uint256 number;
    //        function store(uint256 num) public {
    //            number = num;
    //        }
    //        function retreive() public view returns (uint256){
    //            return number;
    //        }
    //    }

    Address from( "0xca4409573a5129a72edf85d6c51e26760fc9c903" );
    Address contractAddress( "0xd40B3c51D0ECED279b1697DbdF45d4D19b872164" );

    // data to call store()
    bytes data =
        jsToBytes( "0x6057361d0000000000000000000000000000000000000000000000000000000000000016" );

    int64_t maxGas = 50000;

    while ( !CorrectForkInPowPatch::isEnabledInWorkingBlock() )
        usleep( 100 );

    u256 estimate = testClient
                        ->estimateGas( from, 0, contractAddress, data, maxGas, 1000000,
                            GasEstimationCallback() )
                        .first;

#ifdef FAIR
    BOOST_CHECK_EQUAL( estimate, u256( 43524 ) );  // EIP-2929: +2100 cold SLOAD cost
#else
    BOOST_CHECK_EQUAL( estimate, u256( 41424 ) );
#endif
}

BOOST_AUTO_TEST_CASE( consumptionWithRefunds ) {
    TestClientFixture fixture( c_genesisInfoSkaleTest );
    ClientTest* testClient = asClientTest( fixture.ethereum() );

    sleep( 3 );

    dev::eth::simulateMining( *( fixture.ethereum() ), 10 );

    //    This contract is predeployed on SKALE test network
    //    on address 0xD2001300000000000000000000000000000000D3

    //    pragma solidity 0.6.0;
    //    contract Test {
    //            mapping (uint => bool) public a;
    //
    //            function setA(uint x) public {
    //                a[x] = true;
    //                a[x] = false;
    //    }

    Address from = fixture.coinbase.address();
    //            }
    Address contractAddress( "0xD2001300000000000000000000000000000000D3" );

    // data to call method setA(0)
    bytes data =
        jsToBytes( "0xee919d500000000000000000000000000000000000000000000000000000000000000000" );

    int64_t maxGas = 100000;

    u256 balance = testClient->balanceAt( from );
    BOOST_CHECK( balance > 0 );

    while ( !CorrectForkInPowPatch::isEnabledInWorkingBlock() )
        usleep( 100 );

    u256 estimate = testClient
                        ->estimateGas( from, 0, contractAddress, data, maxGas, 1000000,
                            GasEstimationCallback() )
                        .first;

    Json::Value estimateTransaction;
    estimateTransaction["from"] = toJS( from );
    estimateTransaction["to"] = toJS( contractAddress );
    estimateTransaction["data"] = toJS( data );

    estimateTransaction["gas"] = toJS( estimate - 1 );
    BOOST_CHECK( !fixture.importTransactionAndGetStatus( estimateTransaction ) );
    fixture.ethereum()->state().getOriginalDb()->createBlockSnap( 2 );

    estimateTransaction["gas"] = toJS( estimate );
    BOOST_CHECK( fixture.importTransactionAndGetStatus( estimateTransaction ) );
}

BOOST_AUTO_TEST_CASE( consumptionWithRefunds2 ) {
    TestClientFixture fixture( c_genesisInfoSkaleTest );
    ClientTest* testClient = asClientTest( fixture.ethereum() );

    dev::eth::simulateMining( *( fixture.ethereum() ), 10 );

    //    This contract is listed in c_genesisInfoSkaleTest, address:
    //    0xD40b89C063a23eb85d739f6fA9B14341838eeB2b

    //    pragma solidity 0.6.0;
    //    contract Test {
    //        mapping (uint => bool)
    //        public a;
    //        uint public b;

    //        function setA(uint x) public {
    //            a[x] = true;
    //        }

    //        function getA(uint x) public {
    //            if (true == a[x]){
    //                a[x] = false;
    //                b = b + 1;
    //            }
    //        }
    //    }

    Address from = fixture.coinbase.address();

    u256 balance = testClient->balanceAt( from );
    BOOST_CHECK( balance > 0 );

    Address contractAddress( "0xD40b89C063a23eb85d739f6fA9B14341838eeB2b" );

    // setA(3) already "called" (see "storage" in c_genesisInfoSkaleTest)
    // data to call getA(3)
    bytes data =
        jsToBytes( "0xd82cf7900000000000000000000000000000000000000000000000000000000000000003" );

    int64_t maxGas = 100000;

    while ( !CorrectForkInPowPatch::isEnabledInWorkingBlock() )
        usleep( 100 );

    u256 estimate = testClient
                        ->estimateGas( from, 0, contractAddress, data, maxGas, 1000000,
                            GasEstimationCallback() )
                        .first;

    Json::Value estimateTransaction;
    estimateTransaction["from"] = toJS( from );
    estimateTransaction["to"] = toJS( contractAddress );
    estimateTransaction["data"] = toJS( data );

    estimateTransaction["gas"] = toJS( estimate - 1 );
    BOOST_CHECK( !fixture.importTransactionAndGetStatus( estimateTransaction ) );
    fixture.ethereum()->state().getOriginalDb()->createBlockSnap( 2 );

    estimateTransaction["gas"] = toJS( estimate );
    BOOST_CHECK( fixture.importTransactionAndGetStatus( estimateTransaction ) );
}

BOOST_AUTO_TEST_CASE( nonLinearConsumption ) {
    TestClientFixture fixture( c_genesisInfoSkaleTest );
    ClientTest* testClient = asClientTest( fixture.ethereum() );

    dev::eth::simulateMining( *( fixture.ethereum() ), 10 );

    //    This contract is predeployed on SKALE test network
    //    on address 0xD2001300000000000000000000000000000000D4

    //    pragma solidity 0.6.0;
    //    contract Test {
    //
    //            function nonLinearTest(uint maxGasUsed) public {
    //                uint initialGas = gasleft();
    //                uint consumedGas = maxGasUsed - initialGas;
    //                while (initialGas - gasleft() < consumedGas) {}
    //            }
    //            ...
    //    }

    Address from( "0xca4409573a5129a72edf85d6c51e26760fc9c903" );
    Address contractAddress( "0xD2001300000000000000000000000000000000D4" );

    // data to call method test(100000)
    bytes data =
        jsToBytes( "0xd37165fa00000000000000000000000000000000000000000000000000000000000186a0" );

    int64_t maxGas = 100000;

    while ( !CorrectForkInPowPatch::isEnabledInWorkingBlock() )
        usleep( 100 );
    u256 estimate = testClient
                        ->estimateGas( from, 0, contractAddress, data, maxGas, 1000000,
                            GasEstimationCallback() )
                        .first;

    BOOST_CHECK( estimate < u256( maxGas ) );

    maxGas = 50000;
    estimate = testClient
                   ->estimateGas(
                       from, 0, contractAddress, data, maxGas, 1000000, GasEstimationCallback() )
                   .first;

    BOOST_CHECK_EQUAL( estimate, u256( maxGas ) );

    maxGas = 200000;
    estimate = testClient
                   ->estimateGas(
                       from, 0, contractAddress, data, maxGas, 1000000, GasEstimationCallback() )
                   .first;

    BOOST_CHECK_EQUAL( estimate, u256( maxGas ) );
}

BOOST_AUTO_TEST_CASE( consumptionWithReverts ) {
    TestClientFixture fixture( c_genesisInfoSkaleTest );
    ClientTest* testClient = asClientTest( fixture.ethereum() );

    dev::eth::simulateMining( *( fixture.ethereum() ), 10 );

    //    This contract is predeployed on SKALE test network
    //    on address 0xD2001300000000000000000000000000000000D4

    //    pragma solidity 0.6.0;
    //    contract Test {
    //            ...
    //            function testRequire(uint gasConsumed) public {
    //                uint initialGas = gasleft();
    //                while (initialGas - gasleft() < gasConsumed) {}
    //                require(1 == 0);
    //                initialGas = gasleft();
    //                while (initialGas - gasleft() < gasConsumed) {}
    //            }
    //
    //            function testRevert(uint gasConsumed) public {
    //                uint initialGas = gasleft();
    //                while (initialGas - gasleft() < gasConsumed) {}
    //                revert();
    //                initialGas = gasleft();
    //                while (initialGas - gasleft() < gasConsumed) {}
    //            }
    //
    //            function testRequireOff(uint gasConsumed) public {
    //                uint initialGas = gasleft();
    //                while (initialGas - gasleft() < gasConsumed) {}
    //                require(true);
    //                initialGas = gasleft();
    //                while (initialGas - gasleft() < gasConsumed) {}
    //            }
    //    }

    Address from( "0xca4409573a5129a72edf85d6c51e26760fc9c903" );
    Address contractAddress( "0xD2001300000000000000000000000000000000D4" );
    int64_t maxGas = 1000000;

    // data to call method testRequire(50000)
    bytes data =
        jsToBytes( "0xb8bd717f000000000000000000000000000000000000000000000000000000000000c350" );

    while ( !CorrectForkInPowPatch::isEnabledInWorkingBlock() )
        usleep( 100 );

    u256 estimate;
    testClient->withBlockImportBarrier( [&]() {
        estimate = testClient
                       ->estimateGas( from, 0, contractAddress, data, maxGas, 1000000,
                           GasEstimationCallback() )
                       .first;
    } );

    BOOST_CHECK_EQUAL( estimate, u256( maxGas ) );

    // data to call method testRevert(50000)
    data =
        jsToBytes( "0x20987767000000000000000000000000000000000000000000000000000000000000c350" );

    testClient->withBlockImportBarrier( [&]() {
        estimate = testClient
                       ->estimateGas( from, 0, contractAddress, data, maxGas, 1000000,
                           GasEstimationCallback() )
                       .first;
    } );

    BOOST_CHECK_EQUAL( estimate, u256( maxGas ) );

    // data to call method testRequireOff(50000)
    data =
        jsToBytes( "0xfdde8d66000000000000000000000000000000000000000000000000000000000000c350" );

    testClient->withBlockImportBarrier( [&]() {
        estimate = testClient
                       ->estimateGas( from, 0, contractAddress, data, maxGas, 1000000,
                           GasEstimationCallback() )
                       .first;
    } );

    BOOST_CHECK_EQUAL( estimate, u256( 121632 ) );
}

BOOST_AUTO_TEST_CASE( estimateIndependentOfGasPrice ) {
    // FAIR pre-enables London; enable it here too so the regular build checks the same thing
    Json::Value config;
    Json::Reader().parse( c_genesisInfoSkaleTest, config );
    config["skaleConfig"]["sChain"]["LondonForkPatchTimestamp"] = 1;
    TestClientFixture fixture( Json::FastWriter().write( config ) );
    ClientTest* testClient = asClientTest( fixture.ethereum() );

    dev::eth::simulateMining( *( fixture.ethereum() ), 10 );

    Address from( "0xca4409573a5129a72edf85d6c51e26760fc9c903" );
    Address contractAddress( "0xD2001300000000000000000000000000000000D2" );

    // data to call method spendGas(50000)
    bytes data =
        jsToBytes( "0x815b8ab4000000000000000000000000000000000000000000000000000000000000c350" );

    while ( !CorrectForkInPowPatch::isEnabledInWorkingBlock() )
        usleep( 100 );
    BOOST_REQUIRE( LondonForkPatch::isEnabledInWorkingBlock() );

    auto estimate = [&]( u256 const& _gasPrice ) {
        return testClient
            ->estimateGas(
                from, 0, contractAddress, data, 10000000, _gasPrice, GasEstimationCallback() )
            .first;
    };

    // one barrier keeps every estimate on the same pending block
    testClient->withBlockImportBarrier( [&]() {
        // the pending block inherits this base fee; gasPrice 0 and 1 must both be below it
        BOOST_REQUIRE_GT( testClient->blockInfo( LatestBlock ).baseFeePerGas(), u256( 1 ) );

        u256 const expected = estimate( Invalid256 );  // omitted gasPrice uses gasBidPrice()
        BOOST_REQUIRE_GT( expected, u256( 21000 ) );

        BOOST_CHECK_EQUAL( estimate( 0 ), expected );
        BOOST_CHECK_EQUAL( estimate( 1 ), expected );
        BOOST_CHECK_EQUAL( estimate( testClient->gasBidPrice() * 10 ), expected );
    } );
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE( getHistoricNodesData )

#ifndef FAIR
static std::string const c_genesisInfoSkaleIMABLSPublicKeyTest =
    std::string() + R"E(
{
    "sealEngine": "Ethash",
    "params": {
        "accountStartNonce": "0x00",
        "homesteadForkBlock": "0x00",
        "EIP150ForkBlock": "0x00",
        "EIP158ForkBlock": "0x00",
        "byzantiumForkBlock": "0x00",
        "constantinopleForkBlock": "0x00",
        "constantinopleFixForkBlock": "0x00",
        "istanbulForkBlock": "0x00",
        "networkID" : "12313219",
        "chainID": "0x01",
        "maximumExtraDataSize": "0x20",
        "tieBreakingGas": false,
        "minGasLimit": "0x1388",
        "maxGasLimit": "7fffffffffffffff",
        "gasLimitBoundDivisor": "0x0400",
        "minimumDifficulty": "0x020000",
        "difficultyBoundDivisor": "0x0800",
        "durationLimit": "0x0d",
        "blockReward": "0x4563918244F40000"
    },
    "genesis": {
        "nonce": "0x0000000000000042",
        "difficulty": "0x020000",
        "mixHash": "0x0000000000000000000000000000000000000000000000000000000000000000",
        "author": "0x0000000000000000000000000000000000000000",
        "timestamp": "0x00",
        "parentHash": "0x0000000000000000000000000000000000000000000000000000000000000000",
        "extraData": "0x11bbe8db4e347b4e8c937c1c8370e4b5ed33adb3db69cbdb7a38e1e50b1b82fa",
        "gasLimit": "0x47E7C4"
    },
   "skaleConfig": {
    "nodeInfo": {
      "nodeName": "Node1",
      "nodeID": 1112,
      "bindIP": "127.0.0.1",
      "basePort": )E" +
    std::to_string( rand_port ) + R"E(,
      "logLevel": "trace",
      "logLevelProposal": "trace",
      "testSignatures": true
    },
    "sChain": {
        "schainName": "TestChain",
        "schainID": 1,
        "emptyBlockIntervalMs": -1,
        "nodeGroups": {
            "1": {
                "nodes": {
                    "30": [
                        0,
                        30,
                        "0x6180cde2cbbcc6b6a17efec4503a7d4316f8612f411ee171587089f770335f484003ad236c534b9afa82befc1f69533723abdb6ec2601e582b72dcfd7919338b"
                    ]
                },
                "finish_ts": null,
                "bls_public_key": {
                    "blsPublicKey0": "10860211539819517237363395256510340030868592687836950245163587507107792195621",
                    "blsPublicKey1": "2419969454136313127863904023626922181546178935031521540751337209075607503568",
                    "blsPublicKey2": "3399776985251727272800732947224655319335094876742988846345707000254666193993",
                    "blsPublicKey3": "16982202412630419037827505223148517434545454619191931299977913428346639096984"
                }
            },
            "0": {
                "nodes": {
                    "26": [
                        3,
                        26,
                        "0x3a581d62b12232dade30c3710215a271984841657449d1f474295a13737b778266f57e298f123ae80cbab7cc35ead1b62a387556f94b326d5c65d4a7aa2abcba"
                    ]
                },
                "finish_ts": 4294967290,
                "bls_public_key": {
                    "blsPublicKey0": "12457351342169393659284905310882617316356538373005664536506840512800919345414",
                    "blsPublicKey1": "11573096151310346982175966190385407867176668720531590318594794283907348596326",
                    "blsPublicKey2": "13929944172721019694880576097738949215943314024940461401664534665129747139387",
                    "blsPublicKey3": "7375214420811287025501422512322868338311819657776589198925786170409964211914"
                }
            }
        },
        "nodes": [
          { "nodeID": 1112, "owner": "0x0E7d7F1D34a502bD609542576941C3FCc087c588", "ip": "127.0.0.1", "basePort": )E" +
    std::to_string( rand_port ) + R"E(, "schainIndex" : 1, "publicKey": "0xfa"}
        ]
    }
  },
    "accounts": {
        "0000000000000000000000000000000000000001": { "precompiled": { "name": "ecrecover", "linear": { "base": 3000, "word": 0 } } },
        "0000000000000000000000000000000000000002": { "precompiled": { "name": "sha256", "linear": { "base": 60, "word": 12 } } },
        "0000000000000000000000000000000000000003": { "precompiled": { "name": "ripemd160", "linear": { "base": 600, "word": 120 } } },
        "0000000000000000000000000000000000000004": { "precompiled": { "name": "identity", "linear": { "base": 15, "word": 3 } } },
        "0000000000000000000000000000000000000005": { "precompiled": { "name": "modexp", "startingBlock" : "0x2dc6c0" } },
        "0000000000000000000000000000000000000006": { "precompiled": { "name": "alt_bn128_G1_add", "startingBlock" : "0x2dc6c0", "linear": { "base": 500, "word": 0 } } },
        "0000000000000000000000000000000000000007": { "precompiled": { "name": "alt_bn128_G1_mul", "startingBlock" : "0x2dc6c0", "linear": { "base": 40000, "word": 0 } } },
        "0000000000000000000000000000000000000008": { "precompiled": { "name": "alt_bn128_pairing_product", "startingBlock" : "0x2dc6c0" } }
    }
}
)E";
#else
static std::string const c_genesisInfoSkaleIMABLSPublicKeyTest =
    std::string() +
    R"E(
{
    "sealEngine": "Ethash",
    "params": {
        "accountStartNonce": "0x00",
        "homesteadForkBlock": "0x00",
        "EIP150ForkBlock": "0x00",
        "EIP158ForkBlock": "0x00",
        "byzantiumForkBlock": "0x00",
        "constantinopleForkBlock": "0x00",
        "constantinopleFixForkBlock": "0x00",
        "istanbulForkBlock": "0x00",
        "networkID" : "12313219",
        "chainID": "0x01",
        "maximumExtraDataSize": "0x20",
        "tieBreakingGas": false,
        "minGasLimit": "0x1388",
        "maxGasLimit": "7fffffffffffffff",
        "gasLimitBoundDivisor": "0x0400",
        "minimumDifficulty": "0x020000",
        "difficultyBoundDivisor": "0x0800",
        "durationLimit": "0x0d",
        "blockReward": "0x4563918244F40000"
    },
    "genesis": {
        "nonce": "0x0000000000000042",
        "difficulty": "0x020000",
        "mixHash": "0x0000000000000000000000000000000000000000000000000000000000000000",
        "author": "0x0000000000000000000000000000000000000000",
        "timestamp": "0x00",
        "parentHash": "0x0000000000000000000000000000000000000000000000000000000000000000",
        "extraData": "0x11bbe8db4e347b4e8c937c1c8370e4b5ed33adb3db69cbdb7a38e1e50b1b82fa",
        "gasLimit": "0x47E7C4"
    },
   "skaleConfig": {
    "nodeInfo": {
      "nodeName": "Node1",
      "nodeID": 1112,
      "bindIP": "127.0.0.1",
      "basePort": )E" +
    std::to_string( rand_port ) + R"E(,
      "logLevel": "trace",
      "logLevelProposal": "trace",
      "testSignatures": true
    },
    "sChain": {
        "schainName": "TestChain",
        "schainID": 1,
        "emptyBlockIntervalMs": -1,
        "nodeGroups": {
            "1": {
                "nodes": {
                    "30": [
                        0,
                        30,
                        "0x6180cde2cbbcc6b6a17efec4503a7d4316f8612f411ee171587089f770335f484003ad236c534b9afa82befc1f69533723abdb6ec2601e582b72dcfd7919338b"
                    ]
                },
                "finish_ts": null,
                "bls_public_key": {
                    "blsPublicKey0": "10860211539819517237363395256510340030868592687836950245163587507107792195621",
                    "blsPublicKey1": "2419969454136313127863904023626922181546178935031521540751337209075607503568",
                    "blsPublicKey2": "3399776985251727272800732947224655319335094876742988846345707000254666193993",
                    "blsPublicKey3": "16982202412630419037827505223148517434545454619191931299977913428346639096984"
                }
            },
            "0": {
                "nodes": {
                    "26": [
                        3,
                        26,
                        "0x3a581d62b12232dade30c3710215a271984841657449d1f474295a13737b778266f57e298f123ae80cbab7cc35ead1b62a387556f94b326d5c65d4a7aa2abcba"
                    ]
                },
                "finish_ts": 4294967290,
                "bls_public_key": {
                    "blsPublicKey0": "12457351342169393659284905310882617316356538373005664536506840512800919345414",
                    "blsPublicKey1": "11573096151310346982175966190385407867176668720531590318594794283907348596326",
                    "blsPublicKey2": "13929944172721019694880576097738949215943314024940461401664534665129747139387",
                    "blsPublicKey3": "7375214420811287025501422512322868338311819657776589198925786170409964211914"
                }
            }
        },
        "nodes": {
            "1": {
                "group": [
              { "nodeID": 1112, "owner": "0x0E7d7F1D34a502bD609542576941C3FCc087c588", "ip": "127.0.0.1", "basePort": )E" +
    std::to_string( rand_port ) +
    R"E(, "ip6": "::1", "basePort6": 1231, "schainIndex" : 1, "publicKey" : "0xfa"}
                ]
            },
            "-1": {}
        }
    }
  },
    "accounts": {
        "0000000000000000000000000000000000000001": { "precompiled": { "name": "ecrecover", "linear": { "base": 3000, "word": 0 } } },
        "0000000000000000000000000000000000000002": { "precompiled": { "name": "sha256", "linear": { "base": 60, "word": 12 } } },
        "0000000000000000000000000000000000000003": { "precompiled": { "name": "ripemd160", "linear": { "base": 600, "word": 120 } } },
        "0000000000000000000000000000000000000004": { "precompiled": { "name": "identity", "linear": { "base": 15, "word": 3 } } },
        "0000000000000000000000000000000000000005": { "precompiled": { "name": "modexp", "startingBlock" : "0x2dc6c0" } },
        "0000000000000000000000000000000000000006": { "precompiled": { "name": "alt_bn128_G1_add", "startingBlock" : "0x2dc6c0", "linear": { "base": 500, "word": 0 } } },
        "0000000000000000000000000000000000000007": { "precompiled": { "name": "alt_bn128_G1_mul", "startingBlock" : "0x2dc6c0", "linear": { "base": 40000, "word": 0 } } },
        "0000000000000000000000000000000000000008": { "precompiled": { "name": "alt_bn128_pairing_product", "startingBlock" : "0x2dc6c0" } }
    }
}
)E";
#endif

BOOST_AUTO_TEST_CASE( initAndUpdateHistoricConfigFields ) {
    TestClientFixture fixture( c_genesisInfoSkaleIMABLSPublicKeyTest );

    sleep( 3 );

    ClientTest* testClient = asClientTest( fixture.ethereum() );

    BOOST_REQUIRE( testClient );

    std::array< std::string, 4 > imaBLSPublicKeyOnStartUp = {
        "12457351342169393659284905310882617316356538373005664536506840512800919345414",
        "11573096151310346982175966190385407867176668720531590318594794283907348596326",
        "13929944172721019694880576097738949215943314024940461401664534665129747139387",
        "7375214420811287025501422512322868338311819657776589198925786170409964211914"
    };

    std::array< std::string, 4 > imaBLSPublicKeyAfterBlock = {
        "10860211539819517237363395256510340030868592687836950245163587507107792195621",
        "2419969454136313127863904023626922181546178935031521540751337209075607503568",
        "3399776985251727272800732947224655319335094876742988846345707000254666193993",
        "16982202412630419037827505223148517434545454619191931299977913428346639096984"
    };

    BOOST_REQUIRE( testClient->getCurrentBLSPublicKey() == imaBLSPublicKeyOnStartUp );
    BOOST_REQUIRE_EQUAL( testClient->getHistoricNodePublicKey( 0 ),
        "0x3a581d62b12232dade30c3710215a271984841657449d1f474295a13737b778266f57e298f123ae80cbab7cc"
        "35ead1b62a387556f94b326d5c65d4a7aa2abcba" );
    BOOST_REQUIRE_EQUAL( testClient->getHistoricNodeId( 0 ), "26" );
    BOOST_REQUIRE_EQUAL( testClient->getHistoricNodeIndex( 0 ), "3" );

#ifdef FAIR
    BOOST_REQUIRE_EQUAL( testClient->getCurrentEpochId(), 0 );
    auto nextCommitteeBITEInfo = testClient->getNextCommitteeBITEInfo();
    BOOST_REQUIRE( nextCommitteeBITEInfo.first == imaBLSPublicKeyAfterBlock );
    BOOST_REQUIRE_EQUAL( nextCommitteeBITEInfo.second, 1 );
#endif

    testClient->importTransactionsAsBlock( Transactions(),
#ifdef BITE
       DecryptedTransactions{
               std::make_shared< DecryptedCTXTxsMap >(),
               std::make_shared< DecryptedRegularTxsMap >()
           },
#endif
        1000,
#ifdef FAIR
        1,
#endif
        4294967294 );

#ifdef FAIR
    if ( !testClient->updateGroupIfNeeded() )
        testClient->updateHistoricGroupIndex();
#endif

    sleep( 3 );

    BOOST_REQUIRE( testClient->getCurrentBLSPublicKey() == imaBLSPublicKeyAfterBlock );
    BOOST_REQUIRE_EQUAL( testClient->getHistoricNodePublicKey( 0 ),
        "0x6180cde2cbbcc6b6a17efec4503a7d4316f8612f411ee171587089f770335f484003ad236c534b9afa82befc"
        "1f69533723abdb6ec2601e582b72dcfd7919338b" );
    BOOST_REQUIRE_EQUAL( testClient->getHistoricNodeId( 0 ), "30" );
    BOOST_REQUIRE_EQUAL( testClient->getHistoricNodeIndex( 0 ), "0" );
}

#ifndef FAIR
BOOST_AUTO_TEST_CASE( groupIndexAfterBlocks ) {
    std::vector< NodeGroup > nodeGroups( 4 );
    nodeGroups[0].finishTs = 100;
    nodeGroups[1].finishTs = 200;
    nodeGroups[2].finishTs = 300;
    nodeGroups[3].finishTs = uint64_t( -1 );

    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 0, {} ), 0 );
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 0, { 50, 99 } ), 0 );
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 0, { 99, 100 } ), 1 );
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 0, { 150 } ), 1 );
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 1, { 150, 200 } ), 2 );
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 3, { 1000000 } ), 3 );
    // at most one group per block, like the update after each block
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 0, { 350 } ), 1 );
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 0, { 350, 360 } ), 2 );
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 0, { 350, 360, 370 } ), 3 );
    BOOST_REQUIRE_EQUAL(
        Client::getGroupIndexAfterBlocks( nodeGroups, 0, { 350, 360, 370, 380 } ), 3 );
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( {}, 0, { 1000000 } ), 0 );

    nodeGroups[1].finishTs = 100;
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 0, { 100 } ), 1 );
    BOOST_REQUIRE_EQUAL( Client::getGroupIndexAfterBlocks( nodeGroups, 0, { 100, 101 } ), 2 );

    // no current group left
    nodeGroups.pop_back();
    BOOST_REQUIRE_THROW(
        Client::getGroupIndexAfterBlocks( nodeGroups, 2, { 300 } ), std::exception );
}

namespace {

std::array< std::string, 4 > const c_firstGroupBLSPublicKey = {
    "12457351342169393659284905310882617316356538373005664536506840512800919345414",
    "11573096151310346982175966190385407867176668720531590318594794283907348596326",
    "13929944172721019694880576097738949215943314024940461401664534665129747139387",
    "7375214420811287025501422512322868338311819657776589198925786170409964211914"
};

std::array< std::string, 4 > const c_secondGroupBLSPublicKey = {
    "10860211539819517237363395256510340030868592687836950245163587507107792195621",
    "2419969454136313127863904023626922181546178935031521540751337209075607503568",
    "3399776985251727272800732947224655319335094876742988846345707000254666193993",
    "16982202412630419037827505223148517434545454619191931299977913428346639096984"
};

int currentGroupIndex( ClientTest* _client ) {
    auto key = _client->getCurrentBLSPublicKey();
    if ( key == c_firstGroupBLSPublicKey )
        return 0;
    if ( key == c_secondGroupBLSPublicKey )
        return 1;
    return -1;
}

void requireGroupIndex( ClientTest* _client, int _expected ) {
    BOOST_REQUIRE_EQUAL( currentGroupIndex( _client ), _expected );
#ifdef BITE
    BOOST_REQUIRE_EQUAL( _client->getCurrentEpochId(), uint64_t( _expected ) );
#endif
}

struct SchainPatchRestore {
    ChainOperationParams params;
    ~SchainPatchRestore() { SchainPatch::init( params ); }
};

// the first group finishes at 4294967290, blocks before _blockTimestamps are before it
void checkGroupIndexOnStartup( const std::vector< uint64_t >& _blockTimestamps, int _expected ) {
    TestClientFixture fixture( c_genesisInfoSkaleIMABLSPublicKeyTest );

    sleep( 3 );

    ClientTest* testClient = asClientTest( fixture.ethereum() );

    BOOST_REQUIRE( testClient );

    SchainPatchRestore restore{ testClient->chainParams() };

    requireGroupIndex( testClient, 0 );

    for ( uint64_t timestamp : _blockTimestamps ) {
        testClient->importTransactionsAsBlock( Transactions(),
#ifdef BITE
            DecryptedTransactions{ std::make_shared< DecryptedCTXTxsMap >(),
                std::make_shared< DecryptedRegularTxsMap >() },
#endif
            1000, timestamp );
    }

    sleep( 3 );

    // update after each block
    requireGroupIndex( testClient, _expected );

    // startup gives the same index
    testClient->reinitHistoricGroupIndex();
    requireGroupIndex( testClient, _expected );
}

}  // namespace

BOOST_AUTO_TEST_CASE( groupIndexOnStartupFirstBlockAfterFinishTs ) {
    checkGroupIndexOnStartup( { 4294967294 }, 1 );
}

BOOST_AUTO_TEST_CASE( groupIndexOnStartupBlockAtFinishTs ) {
    checkGroupIndexOnStartup( { 4294967290 }, 1 );
}

BOOST_AUTO_TEST_CASE( groupIndexOnStartupBlocksAfterFinishTs ) {
    checkGroupIndexOnStartup( { 4294967294, 4294967295 }, 1 );
}

BOOST_AUTO_TEST_CASE( groupIndexOnStartupBeforeFinishTs ) {
    checkGroupIndexOnStartup( { 4294967280 }, 0 );
}
#endif

BOOST_AUTO_TEST_SUITE_END()

#ifndef FAIR
static std::string const c_skaleConfigString =
    R"E(
{
    "sealEngine": "NoProof",
    "params": {
        "accountStartNonce": "0x00",
        "maximumExtraDataSize": "0x1000000",
        "blockReward": "0x",
        "allowFutureBlocks": true,
        "homesteadForkBlock": "0x00",
        "EIP150ForkBlock": "0x00",
        "EIP158ForkBlock": "0x00",
        "byzantiumForkBlock": "0x00",
        "constantinopleForkBlock": "0x00",
        "constantinopleFixForkBlock": "0x00",
        "istanbulForkBlock": "0x00"
    },
    "genesis": {
        "nonce": "0x0000000000000042",
        "author": "0000000000000010000000000000000000000000",
        "timestamp": "0x00",
        "extraData": "0x",
        "gasLimit": "0x1000000000000",
        "difficulty": "0x020000",
        "mixHash": "0x0000000000000000000000000000000000000000000000000000000000000000"
    },
    "skaleConfig": {
        "nodeInfo": {
            "nodeName": "TestNode",
            "nodeID": 1112,
            "bindIP": "127.0.0.1",
            "basePort": )E" +
    std::to_string( rand_port ) + R"E(,
            "testSignatures": true
        },
        "sChain": {
            "schainName": "TestChain",
            "schainID": 1,
            "snapshotIntervalSec": 5,
            "emptyBlockIntervalMs": 4000,
            "nodes": [
              { "nodeID": 1112, "owner": "0x0E7d7F1D34a502bD609542576941C3FCc087c588", "ip": "127.0.0.1", "basePort": )E" +
    std::to_string( rand_port ) +
    R"E(, "ip6": "::1", "basePort6": 1231, "schainIndex" : 1, "publicKey" : "0xfa"}
            ]
        }
    },
    "accounts": {
        "0000000000000000000000000000000000000001": { "wei": "1", "precompiled": { "name": "ecrecover", "linear": { "base": 3000, "word": 0 } } },
        "0000000000000000000000000000000000000002": { "wei": "1", "precompiled": { "name": "sha256", "linear": { "base": 60, "word": 12 } } },
        "0000000000000000000000000000000000000003": { "wei": "1", "precompiled": { "name": "ripemd160", "linear": { "base": 600, "word": 120 } } },
        "0000000000000000000000000000000000000004": { "wei": "1", "precompiled": { "name": "identity", "linear": { "base": 15, "word": 3 } } },
        "0000000000000000000000000000000000000005": { "wei": "1", "precompiled": { "name": "modexp" } },
        "0000000000000000000000000000000000000006": { "wei": "1", "precompiled": { "name": "alt_bn128_G1_add", "linear": { "base": 500, "word": 0 } } },
        "0000000000000000000000000000000000000007": { "wei": "1", "precompiled": { "name": "alt_bn128_G1_mul", "linear": { "base": 40000, "word": 0 } } },
        "0000000000000000000000000000000000000008": { "wei": "1", "precompiled": { "name": "alt_bn128_pairing_product" } }
    }
}
)E";
#else
static std::string const c_skaleConfigString =
    R"E(
{
    "sealEngine": "NoProof",
    "params": {
        "accountStartNonce": "0x00",
        "maximumExtraDataSize": "0x1000000",
        "blockReward": "0x",
        "allowFutureBlocks": true,
        "homesteadForkBlock": "0x00",
        "EIP150ForkBlock": "0x00",
        "EIP158ForkBlock": "0x00",
        "byzantiumForkBlock": "0x00",
        "constantinopleForkBlock": "0x00",
        "constantinopleFixForkBlock": "0x00",
        "istanbulForkBlock": "0x00"
    },
    "genesis": {
        "nonce": "0x0000000000000042",
        "author": "0000000000000010000000000000000000000000",
        "timestamp": "0x00",
        "extraData": "0x",
        "gasLimit": "0x1000000000000",
        "difficulty": "0x020000",
        "mixHash": "0x0000000000000000000000000000000000000000000000000000000000000000"
    },
    "skaleConfig": {
        "nodeInfo": {
            "nodeName": "TestNode",
            "nodeID": 1112,
            "bindIP": "127.0.0.1",
            "basePort": )E" +
    std::to_string( rand_port ) + R"E(,
            "testSignatures": true
        },
        "sChain": {
            "schainName": "TestChain",
            "schainID": 1,
            "snapshotIntervalSec": 5,
            "emptyBlockIntervalMs": 4000,
            "nodes": {
                "1": {
                    "group": [
                  { "nodeID": 1112, "owner": "0x0E7d7F1D34a502bD609542576941C3FCc087c588", "ip": "127.0.0.1", "basePort": )E" +
    std::to_string( rand_port ) +
    R"E(, "ip6": "::1", "basePort6": 1231, "schainIndex" : 1, "publicKey" : "0xfa"}
                    ]
                },
                "-1": {}
            }
        }
    },
    "accounts": {
        "0000000000000000000000000000000000000001": { "wei": "1", "precompiled": { "name": "ecrecover", "linear": { "base": 3000, "word": 0 } } },
        "0000000000000000000000000000000000000002": { "wei": "1", "precompiled": { "name": "sha256", "linear": { "base": 60, "word": 12 } } },
        "0000000000000000000000000000000000000003": { "wei": "1", "precompiled": { "name": "ripemd160", "linear": { "base": 600, "word": 120 } } },
        "0000000000000000000000000000000000000004": { "wei": "1", "precompiled": { "name": "identity", "linear": { "base": 15, "word": 3 } } },
        "0000000000000000000000000000000000000005": { "wei": "1", "precompiled": { "name": "modexp" } },
        "0000000000000000000000000000000000000006": { "wei": "1", "precompiled": { "name": "alt_bn128_G1_add", "linear": { "base": 500, "word": 0 } } },
        "0000000000000000000000000000000000000007": { "wei": "1", "precompiled": { "name": "alt_bn128_G1_mul", "linear": { "base": 40000, "word": 0 } } },
        "0000000000000000000000000000000000000008": { "wei": "1", "precompiled": { "name": "alt_bn128_pairing_product" } }
    }
}
)E";
#endif


BOOST_AUTO_TEST_SUITE( ClientSnapshotsSuite, *boost::unit_test::precondition( option_all_tests ) )

BOOST_AUTO_TEST_CASE( ClientSnapshotsTest, *boost::unit_test::disabled() ) {
    TestClientSnapshotsFixture fixture( c_skaleConfigString );
    ClientTest* testClient = asClientTest( fixture.ethereum() );

    BOOST_REQUIRE( testClient->getOneBeforeLatestSnapshotBlockNumer() == -1 );

    BOOST_REQUIRE( testClient->getSnapshotHash( 0 ) != dev::h256() );

    // Wait until a snapshot with computed hash appears (block number depends on timing)
    int64_t snapshotBlockNumber = -1;
    for ( int i = 0; i < 30; ++i ) {
        std::this_thread::sleep_for( 1000ms );
        snapshotBlockNumber = testClient->getOneBeforeLatestSnapshotBlockNumer();
        if ( snapshotBlockNumber > 0 )
            break;
    }
    BOOST_REQUIRE( snapshotBlockNumber > 0 );

    std::string snapshotBlockStr = std::to_string( snapshotBlockNumber );

    BOOST_REQUIRE(
        fs::exists( fs::path( fixture.getTmpDataDir() ) / "snapshots" / snapshotBlockStr ) );

    BOOST_REQUIRE( fs::exists( fs::path( fixture.getTmpDataDir() ) / "snapshots" /
                               snapshotBlockStr / "snapshot_hash.txt" ) );

    // Verify that the snapshot hash was propagated as the state root
    dev::h256 snapshotHash = testClient->getSnapshotHash( snapshotBlockNumber );
    BOOST_REQUIRE( snapshotHash != dev::h256() );
    BOOST_REQUIRE( testClient->latestBlock().info().stateRoot() == snapshotHash );

    dev::h256 hash = testClient->hashFromNumber( snapshotBlockNumber );
    uint64_t timestampFromBlockchain = testClient->blockInfo( hash ).timestamp();

    BOOST_REQUIRE_EQUAL(
        timestampFromBlockchain, testClient->getBlockTimestampFromSnapshot( snapshotBlockNumber ) );
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE( ClientRestartSuite )

// A restarting node decodes stored block headers while Client::init runs, and their layout depends
// on the fork patch timestamps (Shanghai adds withdrawalsRoot to headers that carry the Paris
// seal). FAIR pre-enables London and Paris but takes Shanghai from the config, so unless the patch
// parameters are loaded first it rejects its own Shanghai headers and cannot start again.
BOOST_AUTO_TEST_CASE( restartWithShanghaiBlocks ) {
    // Leaves the SchainPatch parameters at their defaults (every patch disabled) for later tests.
    struct PatchReset {
        ~PatchReset() {
            SchainPatch::init( ChainParams() );
            SchainPatch::useLatestBlockTimestamp( 0 );
        }
    } patchReset;

    TransientDirectory dbDir;
    auto const productionLikeChain = []( ChainParams& _chainParams ) {
        // Real chains use the Ethash seal engine: it is what gives a block with a post-Paris
        // parent its seal fields (prevRandao, nonce). NoProof never adds them.
        _chainParams.setSealEngineName( Ethash::name() );
        _chainParams.setPatchTimestamps( { { SchainPatchEnum::BerlinForkPatch, 1 },
            { SchainPatchEnum::LondonForkPatch, 1 }, { SchainPatchEnum::ParisForkPatch, 1 },
            { SchainPatchEnum::ShanghaiForkPatch, 1 } } );
    };

    h256 firstBlockHash;
    BlockHeader firstBlockBeforeRestart;
    {
        TestClientFixture firstRun( "", dbDir.path(), WithExisting::Kill, productionLikeChain );
        Client& client = *firstRun.ethereum();
        // the fixture returns while the first block is being imported; wait until it is the head
        for ( int i = 0; i < 100 && client.number() == 0; ++i )
            std::this_thread::sleep_for( 100ms );
        BOOST_REQUIRE_GE( client.number(), 1u );
        firstBlockHash = client.hashFromNumber( 1 );
        firstBlockBeforeRestart = client.blockInfo( firstBlockHash );
        BOOST_REQUIRE_EQUAL( firstBlockBeforeRestart.hash(), firstBlockHash );
#ifdef FAIR
        // Paris is pre-enabled, so even the first block has the seal and the Shanghai layout
        BOOST_REQUIRE_EQUAL( firstBlockBeforeRestart.sealFieldCount(), 2u );
        BOOST_REQUIRE( firstBlockBeforeRestart.hasWithdrawalsRoot() );
#else
        // The genesis timestamp is 0, so the first block's parent is pre-Paris: the block has no
        // seal and keeps the London layout although it is itself past Shanghai
        BOOST_REQUIRE_EQUAL( firstBlockBeforeRestart.sealFieldCount(), 0u );
        BOOST_REQUIRE( !firstBlockBeforeRestart.hasWithdrawalsRoot() );
#endif
    }

    // A new process starts with no patch parameters loaded
    SchainPatch::init( ChainParams() );
    SchainPatch::useLatestBlockTimestamp( 0 );

    TestClientFixture secondRun( "", dbDir.path(), WithExisting::Trust, productionLikeChain );
    Client& client = *secondRun.ethereum();
    BlockHeader const firstBlockAfterRestart = client.blockInfo( firstBlockHash );
    BOOST_REQUIRE_EQUAL( firstBlockAfterRestart.hash(), firstBlockHash );
    BOOST_REQUIRE_EQUAL( firstBlockAfterRestart.hasWithdrawalsRoot(),
        firstBlockBeforeRestart.hasWithdrawalsRoot() );

    // A block with a post-Paris parent has the seal and, past Shanghai, withdrawalsRoot. The
    // fixture returns while the first block after the restart is being imported.
    for ( int i = 0; i < 100 && client.number() < 2; ++i )
        std::this_thread::sleep_for( 100ms );
    BOOST_REQUIRE_GE( client.number(), 2u );
    h256 const secondBlockHash = client.hashFromNumber( 2 );
    BlockHeader const secondBlock = client.blockInfo( secondBlockHash );
    BOOST_REQUIRE_EQUAL( secondBlock.hash(), secondBlockHash );
    BOOST_REQUIRE_EQUAL( secondBlock.sealFieldCount(), 2u );
    BOOST_REQUIRE( secondBlock.hasWithdrawalsRoot() );
}

// Cancun appends three more fields to the Shanghai layout, so a restarting node must also have the
// Cancun timestamp loaded before it decodes its stored headers.
BOOST_AUTO_TEST_CASE( restartWithCancunBlocks ) {
    struct PatchReset {
        ~PatchReset() {
            SchainPatch::init( ChainParams() );
            SchainPatch::useLatestBlockTimestamp( 0 );
        }
    } patchReset;

    TransientDirectory dbDir;
    auto const productionLikeChain = []( ChainParams& _chainParams ) {
        _chainParams.setSealEngineName( Ethash::name() );
        _chainParams.setPatchTimestamps( { { SchainPatchEnum::BerlinForkPatch, 1 },
            { SchainPatchEnum::LondonForkPatch, 1 }, { SchainPatchEnum::ParisForkPatch, 1 },
            { SchainPatchEnum::ShanghaiForkPatch, 1 }, { SchainPatchEnum::CancunForkPatch, 1 } } );
    };

    // Each run adds one block. The second block is the first whose parent is post-Paris on every
    // build, so it has the seal and the Cancun layout.
    h256 secondBlockHash;
    for ( unsigned run = 1; run <= 2; ++run ) {
        SchainPatch::init( ChainParams() );
        SchainPatch::useLatestBlockTimestamp( 0 );
        TestClientFixture fixture( "", dbDir.path(),
            run == 1 ? WithExisting::Kill : WithExisting::Trust, productionLikeChain );
        Client& client = *fixture.ethereum();
        for ( int i = 0; i < 100 && client.number() < run; ++i )
            std::this_thread::sleep_for( 100ms );
        BOOST_REQUIRE_GE( client.number(), run );
        secondBlockHash = client.hashFromNumber( 2 );
    }

    // A new process starts with no patch parameters loaded
    SchainPatch::init( ChainParams() );
    SchainPatch::useLatestBlockTimestamp( 0 );

    TestClientFixture thirdRun( "", dbDir.path(), WithExisting::Trust, productionLikeChain );
    Client& client = *thirdRun.ethereum();
    BlockHeader const secondBlock = client.blockInfo( secondBlockHash );
    BOOST_REQUIRE_EQUAL( secondBlock.hash(), secondBlockHash );
    BOOST_REQUIRE_EQUAL( secondBlock.sealFieldCount(), 2u );
    BOOST_REQUIRE( secondBlock.hasCancunFields() );
    bytes const storedBlock = client.blockChain().block( secondBlockHash );
    BOOST_REQUIRE_EQUAL( RLP( storedBlock )[0].itemCount(), 20u );
}

BOOST_AUTO_TEST_SUITE_END()
