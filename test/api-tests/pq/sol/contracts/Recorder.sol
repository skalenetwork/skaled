// SPDX-License-Identifier: MIT
pragma solidity ^0.8.20;

// Callee for the account tests.
contract Recorder {
    uint256 public number;
    address public sender;

    error Refused();

    function record(uint256 number_) external payable {
        number = number_;
        sender = msg.sender;
    }

    function refuse() external pure {
        revert Refused();
    }
}
