"""Fixtures shared by the pq tests; suite.py provides w3, deployer and signer_command."""

import json
import subprocess
from dataclasses import dataclass
from pathlib import Path

import pytest

SUITE_DIR = Path(__file__).resolve().parent
GAS_LIMIT = 3_000_000


@dataclass(frozen=True)
class Variant:
    parameter_set: int
    precompile: str
    public_key_size: int
    signature_size: int
    base_gas: int

    @property
    def name(self) -> str:
        return f"mldsa_{self.parameter_set}"


VARIANTS = [
    Variant(44, "0x0000000000000000000000000000000000001012", 1312, 2420, 6500),
    Variant(65, "0x0000000000000000000000000000000000001013", 1952, 3309, 9000),
    Variant(87, "0x0000000000000000000000000000000000001014", 2592, 4627, 13500),
]


@pytest.fixture(scope="module", params=VARIANTS, ids=lambda v: v.name)
def variant(request) -> Variant:
    return request.param


@pytest.fixture(scope="session")
def send(w3, deployer):
    """Sends a contract call or constructor as a transaction and returns its receipt."""

    def send_call(call, value: int = 0):
        tx = call.build_transaction({
            "from": deployer.address,
            "nonce": w3.eth.get_transaction_count(deployer.address),
            "gas": GAS_LIMIT,
            "gasPrice": w3.eth.gas_price,
            "chainId": w3.eth.chain_id,
            "value": value,
        })
        tx_hash = w3.eth.send_raw_transaction(deployer.sign_transaction(tx).raw_transaction)
        return w3.eth.wait_for_transaction_receipt(tx_hash, timeout=120)

    return send_call


@pytest.fixture(scope="session")
def transact(send):
    """Like send, for a transaction that must succeed."""

    def send_successfully(call, value: int = 0):
        receipt = send(call, value)
        assert receipt["status"] == 1, f"transaction {receipt['transactionHash'].hex()} reverted"
        return receipt

    return send_successfully


@pytest.fixture(scope="session")
def factory(w3):
    """Returns a compiled contract, not yet deployed, by name."""

    def load(name: str):
        path = SUITE_DIR / f"sol/artifacts/contracts/{name}.sol/{name}.json"
        artifact = json.loads(path.read_text())
        return w3.eth.contract(abi=artifact["abi"], bytecode=artifact["bytecode"])

    return load


@pytest.fixture(scope="session")
def deploy(factory, transact):
    """Deploys a compiled contract by name and returns it."""

    def deploy_contract(name: str, *arguments):
        contract = factory(name)
        receipt = transact(contract.constructor(*arguments))
        return contract(receipt["contractAddress"])

    return deploy_contract


class Key:
    """An ML-DSA key pair that the signer command derives from a 32-byte seed."""

    def __init__(self, signer_command: list[str], variant: Variant, seed: bytes):
        self._command = signer_command
        self._arguments = [str(variant.parameter_set), seed.hex()]
        # The raw key is the tail of the DER SubjectPublicKeyInfo.
        self.public_key = self._run("public-key")[-variant.public_key_size:]

    def sign(self, message: bytes) -> bytes:
        """A fresh randomized signature: pure ML-DSA, empty context."""
        return self._run("sign", message)

    def _run(self, command: str, message: bytes = b"") -> bytes:
        return subprocess.run(
            [*self._command, command, *self._arguments],
            cwd=SUITE_DIR, input=message, stdout=subprocess.PIPE, check=True,
        ).stdout


@pytest.fixture(scope="module")
def make_key(signer_command, variant):
    return lambda seed: Key(signer_command, variant, seed)
