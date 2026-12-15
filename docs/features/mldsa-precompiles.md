# ML-DSA Signature Verification Precompiles

Three precompiled contracts verify ML-DSA signatures (FIPS 204), one per parameter set.
They follow the interface of the draft EIP-8355; only the addresses differ.

| Name            | Address  | Public key  | Signature   | Base gas |
| --------------- | -------- | ----------- | ----------- | -------- |
| `verifyMLDSA44` | `0x1012` | 1,312 bytes | 2,420 bytes | 6,500    |
| `verifyMLDSA65` | `0x1013` | 1,952 bytes | 3,309 bytes | 9,000    |
| `verifyMLDSA87` | `0x1014` | 2,592 bytes | 4,627 bytes | 13,500   |

## Input

One byte string with no header or ABI encoding:

```
publicKey || signature || message
```

- `publicKey` and `signature` use the standard FIPS 204 byte encoding and have the fixed sizes above.
- `message` is everything after the signature. It may have any length, including zero.
- Verification is pure `ML-DSA.Verify` with an empty context string. Pre-hash ML-DSA is not supported.

## Output

Always 32 bytes, and the call succeeds unless it runs out of gas:

- `1` (big-endian `uint256`) if the signature is valid;
- `0` if the signature is invalid, the key or signature is malformed, or the input is shorter than
  the public key plus the signature.

## Gas

`base + 6 * ceil(messageLength / 32)`, where `messageLength` is the input length minus the public key
and signature sizes, or zero for a shorter input. The price is computed in code; a node refuses to start
if a config entry for one of these functions sets `linear`.

## Activation

The functions are gated by `MlDsaPrecompilePatch` (`mlDsaPrecompilePatchTimestamp` in the `sChain`
section of the config). Until the patch is active, a call to these addresses behaves exactly like a call
to an empty account, in output and in gas, even when the bindings are present in the config.

Each chain binds the functions in its config:

```json
"accounts": {
    "0x0000000000000000000000000000000000001012": { "precompiled": { "name": "verifyMLDSA44", "startingBlock": "0x0" } },
    "0x0000000000000000000000000000000000001013": { "precompiled": { "name": "verifyMLDSA65", "startingBlock": "0x0" } },
    "0x0000000000000000000000000000000000001014": { "precompiled": { "name": "verifyMLDSA87", "startingBlock": "0x0" } }
}
```

The patch gates the three addresses, so a node refuses to start if one of these names is bound to
another address, or another function to one of these addresses.

A node also refuses to start if `mlDsaPrecompilePatchTimestamp` is set (not zero) while one of the
three bindings is missing, so the timestamp must not reach a config before the bindings do.

The bindings must reach a node only after its binary supports these names, because a node refuses to
start with an unknown precompiled name.

## Solidity example

```solidity
// SPDX-License-Identifier: MIT
pragma solidity ^0.8.20;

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
```

Checking `out.length == 32` also makes the call return `false` before activation, when the address
answers with empty output.

Call the functions from a contract. An `eth_call` sent straight to a precompiled address returns no
output in skaled, for these functions as for all others.
