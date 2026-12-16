"""
A smart account owned by an ML-DSA key (sol/contracts/MlDsaAccount.sol), driven the way a wallet
would drive it: every call is authorized by a signature made during the test.

The signer is OpenSSL (signer/mldsa.sh), an implementation independent of the one in skaled.
"""

import pytest
from eth_abi import encode
from web3 import Web3
from web3.exceptions import ContractCustomError
from web3.logs import DISCARD

OWNER_SEED = bytes(range(32))
STRANGER_SEED = bytes(range(32, 64))
FUNDING = 1000
RECIPIENT = Web3.to_checksum_address("0x" + "5a" * 20)
ECRECOVER = Web3.to_checksum_address("0x" + "00" * 19 + "01")

EXECUTE_TYPEHASH = Web3.keccak(
    text="Execute(uint256 chainId,address account,uint256 nonce,address to,uint256 value,"
    "bytes32 dataHash)"
)
MESSAGE_TYPEHASH = Web3.keccak(text="Message(uint256 chainId,address account,bytes32 hash)")
ERC1271_VALID = bytes.fromhex("1626ba7e")
ERC1271_INVALID = bytes.fromhex("ffffffff")

# Gas of an authorized call beyond calldata and signature verification.
MAX_ACCOUNT_GAS = 40_000


@pytest.fixture(scope="module")
def owner(make_key):
    return make_key(OWNER_SEED)


@pytest.fixture(scope="module")
def stranger(make_key):
    return make_key(STRANGER_SEED)


@pytest.fixture(scope="module")
def deploy_account(deploy, variant):
    return lambda key: deploy("MlDsaAccount", variant.precompile, Web3.keccak(key.public_key))


@pytest.fixture(scope="module")
def account(deploy_account, owner, transact):
    funded = deploy_account(owner)
    transact(funded.receive, FUNDING)
    return funded


@pytest.fixture(scope="module")
def recorder(deploy):
    return deploy("Recorder")


def call_data(contract, function: str, *arguments) -> bytes:
    return Web3.to_bytes(hexstr=contract.encode_abi(function, list(arguments)))


def execute_digest(w3, account, to: str, value: int, data: bytes) -> bytes:
    """What the owner signs to authorize the account's next call."""
    return Web3.keccak(encode(
        ["bytes32", "uint256", "address", "uint256", "address", "uint256", "bytes32"],
        [
            EXECUTE_TYPEHASH, w3.eth.chain_id, account.address,
            account.functions.nonce().call(), to, value, Web3.keccak(data),
        ],
    ))


def message_digest(w3, account, message_hash: bytes) -> bytes:
    """What the owner signs to approve message_hash through ERC-1271."""
    return Web3.keccak(encode(
        ["bytes32", "uint256", "address", "bytes32"],
        [MESSAGE_TYPEHASH, w3.eth.chain_id, account.address, message_hash],
    ))


def authorized(w3, account, key, to: str, value: int = 0, data: bytes = b""):
    """The account's next call, signed by key."""
    signature = key.sign(execute_digest(w3, account, to, value, data))
    return account.functions.execute(to, value, data, key.public_key, signature)


def assert_rejected(send, account, call, error: str):
    """The call reverts with the error, and a mined transaction leaves the nonce alone."""
    nonce = account.functions.nonce().call()
    with pytest.raises(ContractCustomError) as raised:
        call.call()
    assert Web3.to_bytes(hexstr=raised.value.data) == Web3.keccak(text=f"{error}()")[:4]
    assert send(call)["status"] == 0
    assert account.functions.nonce().call() == nonce


def test_unknown_verifier_rejected(factory, send, owner):
    constructor = factory("MlDsaAccount").constructor(ECRECOVER, Web3.keccak(owner.public_key))
    assert send(constructor)["status"] == 0


def test_execute_digest(w3, account, recorder):
    """The contract and the wallet side compute the same digest."""
    data = call_data(recorder, "record", 7)
    on_chain = account.functions.executeDigest(recorder.address, 5, data).call()
    assert on_chain == execute_digest(w3, account, recorder.address, 5, data)


def test_execute_call(w3, account, owner, recorder, transact, variant):
    nonce = account.functions.nonce().call()
    number = 1000 + variant.parameter_set
    data = call_data(recorder, "record", number)
    call = authorized(w3, account, owner, recorder.address, data=data)

    receipt = transact(call)

    assert recorder.functions.number().call() == number
    assert recorder.functions.sender().call() == account.address
    assert account.functions.nonce().call() == nonce + 1
    executed = account.events.Executed().process_receipt(receipt)[0]["args"]
    assert (executed["nonce"], executed["to"], executed["value"]) == (nonce, recorder.address, 0)


def test_execute_transfers_value(w3, account, owner, transact):
    account_balance = w3.eth.get_balance(account.address)
    recipient_balance = w3.eth.get_balance(RECIPIENT)

    transact(authorized(w3, account, owner, RECIPIENT, value=100))

    assert w3.eth.get_balance(account.address) == account_balance - 100
    assert w3.eth.get_balance(RECIPIENT) == recipient_balance + 100


def test_execute_gas(w3, account, owner, transact, variant):
    """Calldata dominates: the rest is one verification plus a bounded account overhead."""
    call = authorized(w3, account, owner, RECIPIENT)
    receipt = transact(call)

    calldata = Web3.to_bytes(hexstr=call.build_transaction({"gas": 0, "gasPrice": 0})["data"])
    calldata_gas = sum(16 if byte else 4 for byte in calldata)
    verification_gas = variant.base_gas + 6  # a one-word message
    account_gas = receipt["gasUsed"] - 21_000 - calldata_gas - verification_gas

    assert calldata_gas > 5 * verification_gas
    assert 0 < account_gas <= MAX_ACCOUNT_GAS


def test_replay_rejected(w3, account, owner, recorder, transact, send):
    """A used signature fails, and so does another signature of the same digest."""
    data = call_data(recorder, "record", 1)
    digest = execute_digest(w3, account, recorder.address, 0, data)
    first, second = owner.sign(digest), owner.sign(digest)
    assert first != second

    def execute(signature):
        return account.functions.execute(recorder.address, 0, data, owner.public_key, signature)

    transact(execute(first))

    assert_rejected(send, account, execute(first), "BadSignature")
    assert_rejected(send, account, execute(second), "BadSignature")


def test_other_account_rejected(w3, deploy_account, owner, recorder, transact, send):
    """Two accounts with one owner and equal nonces do not accept each other's signatures."""
    signed_for, other = deploy_account(owner), deploy_account(owner)
    data = call_data(recorder, "record", 2)
    signature = owner.sign(execute_digest(w3, signed_for, recorder.address, 0, data))
    arguments = (recorder.address, 0, data, owner.public_key, signature)

    assert_rejected(send, other, other.functions.execute(*arguments), "BadSignature")
    transact(signed_for.functions.execute(*arguments))


@pytest.mark.parametrize("changed", ["to", "value", "data"])
def test_tampered_call_rejected(w3, account, owner, recorder, send, changed):
    signed = {"to": recorder.address, "value": 0, "data": call_data(recorder, "record", 3)}
    signature = owner.sign(execute_digest(w3, account, **signed))
    tampered = {"to": RECIPIENT, "value": 1, "data": call_data(recorder, "record", 4)}
    sent = signed | {changed: tampered[changed]}

    call = account.functions.execute(
        sent["to"], sent["value"], sent["data"], owner.public_key, signature
    )

    assert_rejected(send, account, call, "BadSignature")


def test_stranger_rejected(w3, account, stranger, send):
    """A valid signature by a key that does not own the account."""
    assert_rejected(send, account, authorized(w3, account, stranger, RECIPIENT, 1), "NotOwner")


def test_corrupted_signature_rejected(w3, account, owner, send):
    signature = bytearray(owner.sign(execute_digest(w3, account, RECIPIENT, 1, b"")))
    signature[len(signature) // 2] ^= 1

    call = account.functions.execute(RECIPIENT, 1, b"", owner.public_key, bytes(signature))

    assert_rejected(send, account, call, "BadSignature")


def test_wrong_sizes_rejected(w3, account, owner, send):
    signature = owner.sign(execute_digest(w3, account, RECIPIENT, 1, b""))

    def execute(public_key, signature):
        return account.functions.execute(RECIPIENT, 1, b"", public_key, signature)

    assert_rejected(send, account, execute(owner.public_key, signature[:-1]), "BadSizes")
    assert_rejected(send, account, execute(owner.public_key + b"\x00", signature), "BadSizes")


def test_failed_inner_call(w3, account, owner, recorder, send):
    """The callee's revert reaches the caller and the signature stays unused."""
    call = authorized(w3, account, owner, recorder.address, data=call_data(recorder, "refuse"))

    assert_rejected(send, account, call, "Refused")


def test_rotate_key(w3, account, owner, stranger, transact, send):
    def rotate_to(key):
        return call_data(account, "rotateKey", Web3.keccak(key.public_key))

    direct = account.functions.rotateKey(Web3.keccak(stranger.public_key))
    assert_rejected(send, account, direct, "NotSelf")

    receipt = transact(authorized(w3, account, owner, account.address, data=rotate_to(stranger)))

    rotated = account.events.KeyRotated().process_receipt(receipt, errors=DISCARD)[0]["args"]
    assert rotated["keyHash"] == Web3.keccak(stranger.public_key)
    assert account.functions.ownerKeyHash().call() == Web3.keccak(stranger.public_key)
    assert_rejected(send, account, authorized(w3, account, owner, RECIPIENT, 1), "NotOwner")

    # The new owner hands the account back, which the tests after this one rely on.
    transact(authorized(w3, account, stranger, account.address, data=rotate_to(owner)))
    assert account.functions.ownerKeyHash().call() == Web3.keccak(owner.public_key)


def test_is_valid_signature(w3, account, owner, stranger):
    """ERC-1271 over a wrapped hash, read with eth_call."""
    message_hash = Web3.keccak(text="order 1")
    digest = message_digest(w3, account, message_hash)
    assert account.functions.messageDigest(message_hash).call() == digest
    signature = owner.public_key + owner.sign(digest)

    def answer(checked_hash: bytes, key_and_signature: bytes) -> bytes:
        return account.functions.isValidSignature(checked_hash, key_and_signature).call()

    assert answer(message_hash, signature) == ERC1271_VALID
    assert answer(Web3.keccak(text="order 2"), signature) == ERC1271_INVALID
    assert answer(message_hash, signature[:-1]) == ERC1271_INVALID
    assert answer(message_hash, stranger.public_key + stranger.sign(digest)) == ERC1271_INVALID
    # The unwrapped hash is not a message the account accepts.
    unwrapped = owner.public_key + owner.sign(message_hash)
    assert answer(message_hash, unwrapped) == ERC1271_INVALID
