// SPDX-License-Identifier: MIT
pragma solidity ^0.8.20;

// MlDsa44 is the example from docs/features/mldsa-precompiles.md; MlDsa65 and MlDsa87 are the
// same for the other two parameter sets.
library MlDsa44 {
    address constant VERIFY = address(0x1012);

    function verify(bytes memory publicKey, bytes memory signature, bytes memory message)
        internal view returns (bool)
    {
        require(publicKey.length == 1312 && signature.length == 2420, "bad ML-DSA-44 sizes");
        (bool ok, bytes memory out) =
            VERIFY.staticcall(abi.encodePacked(publicKey, signature, message));
        return ok && out.length == 32 && abi.decode(out, (uint256)) == 1;
    }
}

library MlDsa65 {
    address constant VERIFY = address(0x1013);

    function verify(bytes memory publicKey, bytes memory signature, bytes memory message)
        internal view returns (bool)
    {
        require(publicKey.length == 1952 && signature.length == 3309, "bad ML-DSA-65 sizes");
        (bool ok, bytes memory out) =
            VERIFY.staticcall(abi.encodePacked(publicKey, signature, message));
        return ok && out.length == 32 && abi.decode(out, (uint256)) == 1;
    }
}

library MlDsa87 {
    address constant VERIFY = address(0x1014);

    function verify(bytes memory publicKey, bytes memory signature, bytes memory message)
        internal view returns (bool)
    {
        require(publicKey.length == 2592 && signature.length == 4627, "bad ML-DSA-87 sizes");
        (bool ok, bytes memory out) =
            VERIFY.staticcall(abi.encodePacked(publicKey, signature, message));
        return ok && out.length == 32 && abi.decode(out, (uint256)) == 1;
    }
}

// Uses the ML-DSA precompiles in state-changing transactions.
contract MlDsaTest {
    event PrecompileCalled(
        address indexed precompile,
        bool success,
        uint256 outputSize,
        uint256 output,
        uint256 gasUsed
    );
    event Verified(bool valid);

    uint256 public acceptedCount;

    // input is publicKey || signature || message; gasUsed covers the STATICCALL only.
    function callPrecompile(address precompile, bytes calldata input) external {
        bytes memory data = input;
        bool success;
        uint256 outputSize;
        uint256 output;
        uint256 gasBefore = gasleft();
        assembly {
            success := staticcall(gas(), precompile, add(data, 0x20), mload(data), 0x00, 0x00)
        }
        uint256 gasUsed = gasBefore - gasleft();
        assembly {
            outputSize := returndatasize()
            if eq(outputSize, 0x20) {
                returndatacopy(0x00, 0x00, 0x20)
                output := mload(0x00)
            }
        }
        if (success && outputSize == 32 && output == 1) {
            acceptedCount += 1;
        }
        emit PrecompileCalled(precompile, success, outputSize, output, gasUsed);
    }

    function verify44(
        bytes calldata publicKey, bytes calldata signature, bytes calldata message
    ) external {
        record(MlDsa44.verify(publicKey, signature, message));
    }

    function verify65(
        bytes calldata publicKey, bytes calldata signature, bytes calldata message
    ) external {
        record(MlDsa65.verify(publicKey, signature, message));
    }

    function verify87(
        bytes calldata publicKey, bytes calldata signature, bytes calldata message
    ) external {
        record(MlDsa87.verify(publicKey, signature, message));
    }

    function record(bool valid) private {
        if (valid) {
            acceptedCount += 1;
        }
        emit Verified(valid);
    }
}
