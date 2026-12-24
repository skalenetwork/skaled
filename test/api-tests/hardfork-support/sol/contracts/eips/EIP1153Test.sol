// SPDX-License-Identifier: MIT
pragma solidity ^0.8.24;

// EIP-1153: transient storage across call frames. Every scenario reports the values it
// observed both as a return value (eth_call) and as an event (transaction).
contract EIP1153Test {
    enum Failure {
        Revert,
        InvalidOpcode,
        OutOfGas
    }

    event Observed(uint256[] values);

    function store(uint256 value) public {
        assembly {
            tstore(0, value)
        }
    }

    function load() public view returns (uint256 value) {
        assembly {
            value := tload(0)
        }
    }

    function storeAndFail(uint256 value, Failure failure) external {
        store(value);
        if (failure == Failure.Revert) revert("inner frame");
        if (failure == Failure.InvalidOpcode) {
            assembly {
                invalid()
            }
        }
        while (true) {}
    }

    function storeHereAndInPeerThenRevert(EIP1153Test peer, uint256 value) external {
        this.store(value);
        peer.store(value);
        revert("parent frame");
    }

    // An inner frame writes 2 and fails: the caller must still read its own 1.
    function innerFailure(Failure failure) external returns (uint256[] memory values) {
        store(1);
        (bool ok, ) = address(this).call{gas: 50000}(
            abi.encodeCall(this.storeAndFail, (2, failure))
        );
        values = new uint256[](2);
        values[0] = ok ? 1 : 0;
        values[1] = load();
        emit Observed(values);
    }

    // Child frames write 2 here and in the peer and return; their parent then reverts.
    function parentRevert(EIP1153Test peer) external returns (uint256[] memory values) {
        store(1);
        (bool ok, ) = address(this).call(
            abi.encodeCall(this.storeHereAndInPeerThenRevert, (peer, 2))
        );
        values = new uint256[](3);
        values[0] = ok ? 1 : 0;
        values[1] = load();
        values[2] = peer.load();
        emit Observed(values);
    }

    // DELEGATECALL writes the caller's transient storage, CALL writes the callee's.
    function storageOwner(EIP1153Test peer) external returns (uint256[] memory values) {
        store(1);
        values = new uint256[](4);
        (bool ok, ) = address(peer).delegatecall(abi.encodeCall(this.store, (7)));
        require(ok);
        values[0] = load();
        values[1] = peer.load();
        peer.store(9);
        values[2] = load();
        values[3] = peer.load();
        emit Observed(values);
    }

    function observe() external returns (uint256[] memory values) {
        values = new uint256[](1);
        values[0] = load();
        emit Observed(values);
    }
}
