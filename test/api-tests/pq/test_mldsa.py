"""
ML-DSA signature verification precompiles (docs/features/mldsa-precompiles.md), called from
a Solidity contract in mined transactions.

Inputs are the EIP-8355 test vectors that the MlDsaPrecompiledTests unit suite also runs.
"""

import json
from pathlib import Path

import pytest

VECTORS_PATH = (
    Path(__file__).resolve().parents[2]
    / "unittests/libdevcrypto/mldsa_vectors/eip8355_test_vectors.json"
)

MLDSA_44 = "0x0000000000000000000000000000000000001012"
# A STATICCALL to a warm address costs 100 gas; the rest is the few opcodes around it.
WARM_CALL_GAS = 100
MAX_CALL_OVERHEAD = 200


@pytest.fixture(scope="module")
def contract(deploy):
    return deploy("MlDsaTest")


@pytest.fixture(scope="module")
def vectors():
    return json.loads(VECTORS_PATH.read_text())


def first_vector(vectors, name_part: str, expected: int) -> dict:
    return next(
        v for v in vectors if name_part in v["Name"] and int(v["Expected"], 16) == expected
    )


def call_precompile(contract, transact, precompile: str, vector: dict):
    """Calls a precompile through the contract and returns what the contract observed."""
    call = contract.functions.callPrecompile(precompile, bytes.fromhex(vector["Input"]))
    return contract.events.PrecompileCalled().process_receipt(transact(call))[0]["args"]


@pytest.fixture(scope="module")
def call_overhead(contract, transact, vectors):
    """Gas the contract spends around a precompile call, taken from the short-input vector."""
    vector = first_vector(vectors, "input shorter than PK", 0)
    observed = call_precompile(contract, transact, MLDSA_44, vector)
    assert (observed["success"], observed["outputSize"], observed["output"]) == (True, 32, 0)
    overhead = observed["gasUsed"] - vector["Gas"]
    # A cold address would add 2500 gas.
    assert WARM_CALL_GAS <= overhead <= MAX_CALL_OVERHEAD
    return overhead


@pytest.mark.parametrize("expected", [1, 0], ids=["valid", "invalid"])
def test_precompile(contract, transact, vectors, call_overhead, variant, expected):
    """The call succeeds, returns the vector's 32-byte word and costs the vector's gas."""
    vector = first_vector(vectors, variant.name, expected)
    accepted_before = contract.functions.acceptedCount().call()

    observed = call_precompile(contract, transact, variant.precompile, vector)

    assert (observed["success"], observed["outputSize"], observed["output"]) == (True, 32, expected)
    assert observed["gasUsed"] == vector["Gas"] + call_overhead
    assert contract.functions.acceptedCount().call() == accepted_before + expected


def test_library(contract, transact, vectors, variant):
    """The Solidity library accepts a signed message and rejects a changed one."""
    data = bytes.fromhex(first_vector(vectors, variant.name, 1)["Input"])
    header_size = variant.public_key_size + variant.signature_size
    public_key = data[:variant.public_key_size]
    signature = data[variant.public_key_size:header_size]
    message = data[header_size:]
    verify = contract.get_function_by_name(f"verify{variant.parameter_set}")

    def verified(candidate: bytes) -> bool:
        receipt = transact(verify(public_key, signature, candidate))
        return contract.events.Verified().process_receipt(receipt)[0]["args"]["valid"]

    accepted_before = contract.functions.acceptedCount().call()
    assert verified(message)
    assert not verified(message + b"\x00")
    assert contract.functions.acceptedCount().call() == accepted_before + 1
