#include <skutils/eth_utils.h>
#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <cstdint>
#include <string>

using skutils::eth::call_error_message_2_str;
using skutils::eth::vec_bytes;

BOOST_AUTO_TEST_SUITE( SkUtils )
BOOST_AUTO_TEST_SUITE( eth_utils )

static void appendWord( vec_bytes& b, uint32_t n ) {
    b.insert( b.end(), 28, 0 );
    for ( int shift = 24; shift >= 0; shift -= 8 )
        b.push_back( uint8_t( n >> shift ) );
}

// Error(string) as a contract returns it, with any offset and length. The text is padded with
// zeros to a multiple of 32 bytes.
static vec_bytes errorMessage( const std::string& text, uint32_t length, uint32_t offset = 32 ) {
    vec_bytes b{ 0x08, 0xc3, 0x79, 0xa0 };
    appendWord( b, offset );
    appendWord( b, length );
    b.insert( b.end(), text.begin(), text.end() );
    b.resize( 4 + 32 + 32 + ( text.size() + 31 ) / 32 * 32 );
    return b;
}

BOOST_AUTO_TEST_CASE( error_message_is_decoded ) {
    // the last one is larger than the stack of a thread
    for ( size_t size : { 0, 1, 31, 32, 33, 1000, 16 * 1024 * 1024 } ) {
        const std::string text( size, 'a' );
        BOOST_REQUIRE( call_error_message_2_str( errorMessage( text, text.size() ) ) == text );
    }
    const std::string withZero( "ab\0cd", 5 );
    BOOST_REQUIRE_EQUAL( call_error_message_2_str( errorMessage( withZero, 5 ) ), "ab" );
}

BOOST_AUTO_TEST_CASE( other_data_has_no_message ) {
    BOOST_REQUIRE_EQUAL( call_error_message_2_str( {} ), "" );
    BOOST_REQUIRE_EQUAL( call_error_message_2_str( { 0x08, 0xc3, 0x79, 0xa0 } ), "" );
    for ( size_t i = 0; i < 4; ++i ) {
        vec_bytes b = errorMessage( "text", 4 );
        ++b[i];
        BOOST_REQUIRE_EQUAL( call_error_message_2_str( b ), "" );
    }
}

// not what the ABI says, but block hashes depend on it
BOOST_AUTO_TEST_CASE( only_the_last_4_bytes_of_a_word_count ) {
    vec_bytes b = errorMessage( "text", 4 );
    std::fill_n( b.begin() + 4, 28, 0xff );
    std::fill_n( b.begin() + 4 + 32, 28, 0xff );
    BOOST_REQUIRE_EQUAL( call_error_message_2_str( b ), "text" );
    // this offset wraps around to the first byte of the data
    BOOST_REQUIRE_EQUAL(
        call_error_message_2_str( errorMessage( "text", 4, 0xffffffdcu ) ), "\x08\xc3\x79\xa0" );
}

BOOST_AUTO_TEST_CASE( message_ends_with_the_data_whatever_length_it_claims ) {
    BOOST_REQUIRE_EQUAL( call_error_message_2_str( errorMessage( "text", 2 ) ), "te" );
    const std::string noPadding( 32, 'a' );
    for ( uint32_t length : { 33u, 1000u, 0x10000000u, 0x7fffffffu, 0x80000000u, 0xffffffffu } ) {
        BOOST_REQUIRE_EQUAL( call_error_message_2_str( errorMessage( "text", length ) ), "text" );
        BOOST_REQUIRE_EQUAL(
            call_error_message_2_str( errorMessage( noPadding, length ) ), noPadding );
    }
}

BOOST_AUTO_TEST_CASE( offset_outside_of_the_data_gives_no_message ) {
    BOOST_REQUIRE_EQUAL( call_error_message_2_str( errorMessage( "text", 32, 34 ) ), "xt" );
    // the first one is right after the last byte
    for ( uint32_t offset : { 64u, 65u, 0x10000000u, 0x7fffffffu, 0x80000000u, 0xffffffdbu } )
        for ( uint32_t length : { 0u, 4u, 0xffffffffu } )
            BOOST_REQUIRE_EQUAL(
                call_error_message_2_str( errorMessage( "text", length, offset ) ), "" );
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
