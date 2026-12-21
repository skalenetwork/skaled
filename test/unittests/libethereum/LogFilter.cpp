/*
    Copyright (C) 2026-present, SKALE Labs

    This file is part of skaled.

    skaled is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    skaled is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with skaled.  If not, see <http://www.gnu.org/licenses/>.
*/

#include <libdevcore/SHA3.h>
#include <libethereum/LogFilter.h>
#include <test/tools/libtesteth/TestHelper.h>

#include <boost/test/unit_test.hpp>

#include <random>
#include <vector>

using namespace std;
using namespace dev;
using namespace dev::eth;
using namespace dev::test;

BOOST_FIXTURE_TEST_SUITE( LogFilterSuite, TestOutputHelperFixture )

// bloomMatcher() replaced bloomPossibilities() in log queries, so it has to accept exactly the
// blooms that include at least one of the possibilities
BOOST_AUTO_TEST_CASE( bloomMatcherAgreesWithBloomPossibilities ) {
    mt19937 rng( 20261119 );
    auto randomHash = [&rng]() {
        h256 h;
        for ( auto& b : h.asArray() )
            b = static_cast< _byte_ >( rng() );
        return h;
    };

    // filters and blooms draw from the same small pools, so that matches are frequent
    vector< Address > addressPool;
    vector< h256 > topicPool;
    for ( unsigned i = 0; i < 5; ++i ) {
        addressPool.push_back( right160( randomHash() ) );
        topicPool.push_back( randomHash() );
    }

    size_t cntAccepted = 0, cntRefused = 0;
    for ( unsigned round = 0; round < 5000; ++round ) {
        LogFilter filter;
        for ( unsigned i = rng() % 4; i > 0; --i )
            filter.address( addressPool[rng() % addressPool.size()] );
        for ( unsigned position = 0; position < 4; ++position )
            for ( unsigned i = rng() % 3; i > 0; --i )
                filter.topic( position, topicPool[rng() % topicPool.size()] );
        if ( filter.isRangeFilter() )
            continue;

        // a bloom of a few items from the pools, like the bloom of a block with a few logs
        LogBloom bloom;
        for ( unsigned i = rng() % 9; i > 0; --i ) {
            if ( rng() % 2 )
                bloom.shiftBloom< 3 >( sha3( addressPool[rng() % addressPool.size()] ) );
            else
                bloom.shiftBloom< 3 >( sha3( topicPool[rng() % topicPool.size()] ) );
        }

        bool isIncludingPossibility = false;
        for ( LogBloom const& possibility : filter.bloomPossibilities() )
            if ( bloom.contains( possibility ) ) {
                isIncludingPossibility = true;
                break;
            }

        const auto bloomMatcher = filter.bloomMatcher();
        BOOST_REQUIRE_EQUAL( bloomMatcher( bloom ), isIncludingPossibility );
        BOOST_REQUIRE_EQUAL( filter.matches( bloom ), isIncludingPossibility );
        ( isIncludingPossibility ? cntAccepted : cntRefused )++;
    }
    // the comparison above means something only if both answers were seen
    BOOST_REQUIRE_GT( cntAccepted, 100 );
    BOOST_REQUIRE_GT( cntRefused, 100 );
}

// with this many addresses and topics the possibilities cannot even be listed: there are 300^5
BOOST_AUTO_TEST_CASE( bloomMatcherHandlesBigFilters ) {
    const unsigned cntItems = 300;
    LogFilter filter;
    for ( unsigned i = 1; i <= cntItems; ++i ) {
        filter.address( Address( i ) );
        for ( unsigned position = 0; position < 4; ++position )
            filter.topic( position, h256( u256( position * 1000 + i ) ) );
    }
    const auto bloomMatcher = filter.bloomMatcher();

    // one address and one topic for every position
    LogBloom bloom;
    bloom.shiftBloom< 3 >( sha3( Address( 17 ) ) );
    for ( unsigned position = 0; position < 4; ++position )
        bloom.shiftBloom< 3 >( sha3( h256( u256( position * 1000 + cntItems ) ) ) );
    BOOST_REQUIRE( bloomMatcher( bloom ) );
    BOOST_REQUIRE( filter.matches( bloom ) );

    // nothing for the last topic position
    LogBloom incompleteBloom;
    incompleteBloom.shiftBloom< 3 >( sha3( Address( 17 ) ) );
    for ( unsigned position = 0; position < 3; ++position )
        incompleteBloom.shiftBloom< 3 >( sha3( h256( u256( position * 1000 + cntItems ) ) ) );
    BOOST_REQUIRE( !bloomMatcher( incompleteBloom ) );
    BOOST_REQUIRE( !filter.matches( incompleteBloom ) );

    BOOST_REQUIRE( !bloomMatcher( LogBloom() ) );
}

BOOST_AUTO_TEST_CASE( filterSizeIsLimited ) {
    LogFilter filter;
    for ( unsigned i = 1; i <= LogFilter::c_maxAddresses; ++i )
        filter.address( Address( i ) );
    // a repeated address takes no room
    BOOST_REQUIRE_NO_THROW( filter.address( Address( 1 ) ) );
    BOOST_REQUIRE_THROW( filter.address( Address( LogFilter::c_maxAddresses + 1 ) ), LogFilterTooBig );
    BOOST_REQUIRE_EQUAL( filter.getAddresses().size(), LogFilter::c_maxAddresses );

    for ( unsigned position = 0; position < 4; ++position ) {
        for ( unsigned i = 1; i <= LogFilter::c_maxTopicsPerPosition; ++i )
            filter.topic( position, h256( i ) );
        BOOST_REQUIRE_NO_THROW( filter.topic( position, h256( 1 ) ) );
        BOOST_REQUIRE_THROW(
            filter.topic( position, h256( LogFilter::c_maxTopicsPerPosition + 1 ) ),
            LogFilterTooBig );
        BOOST_REQUIRE_EQUAL( filter.getTopics()[position].size(), LogFilter::c_maxTopicsPerPosition );
    }
    // positions past the fourth are ignored, as before
    BOOST_REQUIRE_NO_THROW( filter.topic( 4, h256( LogFilter::c_maxTopicsPerPosition + 1 ) ) );
}

// a log that has fewer topics than a position the filter asks about must not match it, and must
// not be read past its last topic
BOOST_AUTO_TEST_CASE( receiptMatchingChecksTopicCount ) {
    const Address address( 0x1234 );
    const h256 topicA( 0xa ), topicB( 0xb );
    LogFilter filter;
    filter.topic( 1, topicA );

    TransactionReceipt oneTopic( uint8_t( 1 ), 21000, { LogEntry( address, { topicA }, bytes() ) } );
    BOOST_REQUIRE( filter.matches( oneTopic ).empty() );

    TransactionReceipt twoTopics( uint8_t( 1 ), 21000, { LogEntry( address, { topicB, topicA }, bytes() ) } );
    BOOST_REQUIRE_EQUAL( filter.matches( twoTopics ).size(), 1 );

    TransactionReceipt mixed( uint8_t( 1 ), 21000,
        { LogEntry( address, { topicA }, bytes() ), LogEntry( address, {}, bytes() ),
            LogEntry( address, { topicB, topicA, topicB }, bytes() ) } );
    LogEntries matched = filter.matches( mixed );
    BOOST_REQUIRE_EQUAL( matched.size(), 1 );
    BOOST_REQUIRE_EQUAL( matched[0].topics.size(), 3 );
}

BOOST_AUTO_TEST_SUITE_END()
