# ML-DSA verification vectors

The ACVP and Wycheproof files are used by `test/unittests/libdevcrypto/MlDsa.cpp`. Only cases that
`dev::crypto::mldsaVerify` can run are kept: pure ML-DSA (FIPS 204 `ML-DSA.Verify`) with an empty
context string. These files are minified JSON.

`testeth` looks for them in this directory of the source tree it was built from. To run the binary
from another checkout, set the `MLDSA_VECTORS_DIR` environment variable to the directory that holds
them.

## `acvp_mldsa_sigver_pure_empty_context.json`

- Source: NIST ACVP-Server, https://github.com/usnistgov/ACVP-Server, commit
  `c719d09ba78c58c8a2083f0967c23fafb2e088bc`, `gen-val/json-files/ML-DSA-sigVer-FIPS204/`
  (`prompt.json` joined with `testPassed` from `expectedResults.json`).
- Licence: produced by NIST, not subject to copyright protection in the United States (see the
  repository's README).
- Filter: test groups with `signatureInterface` `external` and `preHash` `pure`, tests with an empty
  `context`. Kept fields: `tcId`, `parameterSet`, `pk`, `message`, `signature`, `testPassed`.

This leaves 4 cases (tcId 2, 6, 40, 72), all expected to fail. No passing ACVP case has an empty
context, so none can be expressed through `mldsaVerify`. Positive known-answer coverage comes from the
Wycheproof valid cases and from the sign-then-verify round trip with the library's signer.

## `wycheproof_mldsa_{44,65,87}_verify_empty_context.json`

- Source: C2SP Wycheproof, https://github.com/C2SP/wycheproof, commit
  `c0cfeee0654850a5f407628a00381e6e685227cd`, `testvectors_v1/mldsa_{44,65,87}_verify_test.json`.
- Licence: Apache License 2.0.
- Filter: tests without a `ctx` or with an empty one. Kept fields: `algorithm`; per group `publicKey`;
  per test `tcId`, `comment`, `msg`, `sig`, `result`, `flags`.

This leaves 173, 203 and 234 cases.

## `eip8355_test_vectors.json`

- Source: Ethereum EIPs, https://github.com/ethereum/EIPs, commit
  `b10b1fb797ca0432cd9892cb9b2f0ede8301bec0`, `assets/eip-8355/test-vectors.json`, unchanged.
- Licence: CC0 1.0.

60 calls of the EIP-8355 precompiles with the expected output and gas, used by `mlDsaEipVectors` in
`test/unittests/libethereum/PrecompiledTest.cpp`. Nine of them are Wycheproof cases with a non-empty
context, which the precompiles must reject.
