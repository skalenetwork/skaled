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
/** @file JsonUtils.cpp
 * @date 2026
 * Tests that the Main Net endpoint is hidden from config JSON before it is logged.
 */

#include <libdevcore/JsonUtils.h>
#include <test/tools/libtesteth/TestOutputHelper.h>
#include <boost/test/unit_test.hpp>

using namespace dev;
using namespace dev::test;

BOOST_FIXTURE_TEST_SUITE( JsonUtilsTests, TestOutputHelperFixture )

BOOST_AUTO_TEST_CASE( redactMainNetUrlCompact ) {
    std::string const json = R"({"nodeInfo":{"imaMainNet":"https://geth:8545/key","nodeID":1}})";
    std::string const expected = R"({"nodeInfo":{"imaMainNet":"<hidden>","nodeID":1}})";
    BOOST_CHECK_EQUAL( redactMainNetUrl( json ), expected );
}

BOOST_AUTO_TEST_CASE( redactMainNetUrlPrettyAndEscaped ) {
    std::string const json = "{\n    \"imaMainNet\" : \"http://geth\\\"/x\",\n    \"a\" : 1\n}";
    std::string const expected = "{\n    \"imaMainNet\" : \"<hidden>\",\n    \"a\" : 1\n}";
    BOOST_CHECK_EQUAL( redactMainNetUrl( json ), expected );
}

BOOST_AUTO_TEST_CASE( redactMainNetUrlAllOccurrences ) {
    std::string const json = R"({"imaMainNet":"http://a","x":{"imaMainNet":"http://b"}})";
    std::string const expected = R"({"imaMainNet":"<hidden>","x":{"imaMainNet":"<hidden>"}})";
    BOOST_CHECK_EQUAL( redactMainNetUrl( json ), expected );
}

BOOST_AUTO_TEST_CASE( redactMainNetUrlMalformedJson ) {
    // a syntax error elsewhere must not stop the redaction
    std::string const json = R"({"imaMainNet": "http://geth:8545", "nodeID": })";
    std::string const expected = R"({"imaMainNet": "<hidden>", "nodeID": })";
    BOOST_CHECK_EQUAL( redactMainNetUrl( json ), expected );

    // a file cut off in the middle of the value
    std::string const truncated = R"({"imaMainNet": "http://geth:85)";
    std::string const truncatedExpected = R"({"imaMainNet": "<hidden>")";
    BOOST_CHECK_EQUAL( redactMainNetUrl( truncated ), truncatedExpected );
}

BOOST_AUTO_TEST_CASE( redactMainNetUrlKeepsOtherFields ) {
    std::string const json = R"({"imaMessageProxyMainNet":"0x12","sgxServerUrl":"https://sgx"})";
    BOOST_CHECK_EQUAL( redactMainNetUrl( json ), json );

    // "imaMainNet" as a value rather than a key
    std::string const asValue = R"({"name":"imaMainNet","url":"http://other"})";
    BOOST_CHECK_EQUAL( redactMainNetUrl( asValue ), asValue );
}

BOOST_AUTO_TEST_SUITE_END()
