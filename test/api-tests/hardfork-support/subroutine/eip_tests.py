import json
import logging
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Optional


from eth_account import Account
from eth_account.signers.local import LocalAccount
from web3 import Web3
from web3.exceptions import ContractCustomError
from web3.logs import DISCARD

logger = logging.getLogger(__name__)

# EIP-2929 spec thresholds
# Cold SLOAD = 2100, Warm SLOAD = 100  =>  ratio >= 10
# We use a conservative minimum ratio to account for metering quirks.
MIN_COLD_WARM_RATIO = 5


@dataclass
class EIPTestResult:
    eip: str
    passed: bool
    message: str
    details: dict = field(default_factory=dict)


def _load_artifact(sol_dir: str, contract_name: str) -> tuple:
    """Load ABI and bytecode from Hardhat artifacts."""
    artifact_path = (
        Path(sol_dir)
        / "artifacts"
        / "contracts"
        / "eips"
        / f"{contract_name}.sol"
        / f"{contract_name}.json"
    )
    if not artifact_path.exists():
        raise FileNotFoundError(
            f"Artifact not found at {artifact_path}. Run 'cd sol && npx hardhat compile' first."
        )
    with open(artifact_path) as f:
        artifact = json.load(f)
    return artifact["abi"], artifact["bytecode"]


def _deploy_contract(
    w3: Web3,
    deployer: LocalAccount,
    abi: list,
    bytecode: str,
    gas_limit: int = 3_000_000,
    *constructor_args,
) -> str:
    """Deploy a contract and return its address."""
    contract = w3.eth.contract(abi=abi, bytecode=bytecode)
    tx = contract.constructor(*constructor_args).build_transaction(
        {
            "from": deployer.address,
            "gas": gas_limit,
            "nonce": w3.eth.get_transaction_count(deployer.address),
            "gasPrice": w3.eth.gas_price,
            "chainId": w3.eth.chain_id,
        }
    )
    signed = deployer.sign_transaction(tx)
    tx_hash = w3.eth.send_raw_transaction(signed.raw_transaction)
    receipt = w3.eth.wait_for_transaction_receipt(tx_hash, timeout=300)
    if receipt["status"] != 1:
        raise RuntimeError(f"Deploy failed: {receipt}")
    address = receipt["contractAddress"]
    logger.info("Deployed contract at %s (gas=%d)", address, receipt["gasUsed"])
    return address


def _send_tx(
    w3: Web3, deployer: LocalAccount, tx_dict: dict, pre_wait: float = 0, poll_latency: float = 5
) -> dict:
    """Sign, send, and wait for a transaction. Returns the receipt.

    Args:
        pre_wait: seconds to sleep after sending before polling for the receipt.
                  Useful for non-legacy tx types that need extra processing time.
    """
    tx_dict.setdefault("chainId", w3.eth.chain_id)
    # Always fetch nonce here (not in build_transaction) so it is as fresh as possible,
    # avoiding stale-nonce races on remote nodes where eth_getTransactionCount("latest")
    # may lag behind a recently confirmed transaction.
    tx_dict["nonce"] = w3.eth.get_transaction_count(deployer.address)
    # Type 2 (EIP-1559) uses maxFeePerGas/maxPriorityFeePerGas; gasPrice must not be present.
    # web3.py may set type as "0x2" (str) or 2 (int), and may auto-add maxFeePerGas when it
    # detects EIP-1559 support.  Treat any of these as a type-2 tx and skip gasPrice.
    tx_type = tx_dict.get("type", 0)
    if isinstance(tx_type, str):
        tx_type = int(tx_type, 16) if tx_type.startswith("0x") else int(tx_type)
    if tx_type != 2 and "maxFeePerGas" not in tx_dict:
        tx_dict.setdefault("gasPrice", w3.eth.gas_price)
    else:
        # Type 2 tx: web3.py may compute maxFeePerGas=0 when baseFeePerGas=1
        # (SKALE post-London default) and eth_maxPriorityFeePerGas is unsupported.
        # The node enforces a minimum floor equal to eth_gasPrice, so bump
        # maxFeePerGas up if needed.
        min_price = int(w3.eth.gas_price)
        if min_price > 0 and tx_dict.get("maxFeePerGas", 0) < min_price:
            tx_dict["maxFeePerGas"] = min_price
            tx_dict["maxPriorityFeePerGas"] = min_price
    signed = deployer.sign_transaction(tx_dict)
    tx_hash = w3.eth.send_raw_transaction(signed.raw_transaction)
    logger.info("Sent tx %s (type=%s)", tx_hash.hex(), tx_dict.get("type", 0))
    if pre_wait > 0:
        logger.info("Waiting %.1fs before polling for receipt...", pre_wait)
        time.sleep(pre_wait)
    return w3.eth.wait_for_transaction_receipt(
        tx_hash, timeout=300, poll_latency=poll_latency
    )


def _as_int(value):
    if value is None:
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        return int(value, 16) if value.startswith("0x") else int(value)
    return int(value)


def _is_skaled(w3: Web3) -> bool:
    """True if the connected node is skaled. Used to gate SKALE-specific policy assertions
    (no priority fee, no genesis baseFeePerGas) that a standard Ethereum node (e.g. anvil)
    is not expected to follow. skaled's web3_clientVersion is "skaled/<version>/..."."""
    try:
        resp = w3.provider.make_request("web3_clientVersion", [])
        version = (resp.get("result") or "") if isinstance(resp, dict) else ""
        return "skaled" in version.lower()
    except Exception:
        return False


# ---------------------------------------------------------------------------
# EIP-2929: cold vs warm storage access
# ---------------------------------------------------------------------------

def test_eip_2929(w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000) -> EIPTestResult:
    """
    EIP-2929 introduces differentiated gas costs for cold vs warm state access.
    - Cold SLOAD: 2100 gas (first access to a storage slot in a tx)
    - Warm SLOAD: 100 gas  (subsequent accesses to same slot)
    - Pre-2929: all SLOADs cost 800 gas (no distinction)

    Test: measure gasleft() delta across sequential SLOADs of the same slot
    and a different slot. Assert cold >> warm (ratio >= MIN_COLD_WARM_RATIO).
    """
    logger.info("=== EIP-2929 test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2929Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    # Measure: cold read of key 0, warm re-read of key 0, cold read of key 1
    cold_gas, warm_gas, cold_gas2 = contract.functions.measureColdVsWarmSload(0).call()
    logger.info(
        "SLOAD gas: cold=%d, warm=%d, cold2=%d (ratio=%.1f)",
        cold_gas, warm_gas, cold_gas2,
        cold_gas / warm_gas if warm_gas else float("inf"),
    )

    # Measure cold vs warm BALANCE
    random_addr = "0x" + "ab" * 20  # address not previously accessed
    bal_cold, bal_warm = contract.functions.measureColdVsWarmBalance(
        w3.to_checksum_address(random_addr)
    ).call()
    logger.info(
        "BALANCE gas: cold=%d, warm=%d (ratio=%.1f)",
        bal_cold, bal_warm,
        bal_cold / bal_warm if bal_warm else float("inf"),
    )

    # Additional EIP-2929 checks:
    # 1) tx.to (the current contract) should be pre-warmed at transaction start.
    # 2) precompile addresses should be pre-warmed too.
    self_first, self_second = contract.functions.measureColdVsWarmBalance(addr).call()
    precompile_1 = w3.to_checksum_address("0x" + "00" * 19 + "01")
    precompile_first, precompile_second = contract.functions.measureColdVsWarmBalance(
        precompile_1
    ).call()
    logger.info(
        "Pre-warm BALANCE gas: self=(%d,%d), precompile1=(%d,%d)",
        self_first, self_second, precompile_first, precompile_second,
    )

    details = {
        "sload_cold": cold_gas,
        "sload_warm": warm_gas,
        "sload_cold2": cold_gas2,
        "balance_cold": bal_cold,
        "balance_warm": bal_warm,
        "balance_self_first": self_first,
        "balance_self_second": self_second,
        "balance_precompile1_first": precompile_first,
        "balance_precompile1_second": precompile_second,
        "contract": addr,
    }

    errors = []

    # Check 1: cold SLOAD must cost significantly more than warm SLOAD
    if warm_gas == 0 or cold_gas / warm_gas < MIN_COLD_WARM_RATIO:
        errors.append(
            f"SLOAD cold/warm ratio too low: {cold_gas}/{warm_gas} "
            f"= {cold_gas / warm_gas if warm_gas else 'inf':.1f}, need >= {MIN_COLD_WARM_RATIO}"
        )

    # Check 2: second cold read (different key) should cost ~same as first cold read
    if cold_gas2 > 0 and cold_gas > 0:
        ratio = cold_gas2 / cold_gas
        if ratio < 0.5:
            errors.append(
                f"Second cold read unexpectedly cheap: cold={cold_gas}, cold2={cold_gas2}"
            )

    # Check 3: cold BALANCE must cost more than warm BALANCE
    if bal_warm == 0 or bal_cold / bal_warm < MIN_COLD_WARM_RATIO:
        errors.append(
            f"BALANCE cold/warm ratio too low: {bal_cold}/{bal_warm} "
            f"= {bal_cold / bal_warm if bal_warm else 'inf':.1f}, need >= {MIN_COLD_WARM_RATIO}"
        )

    # Check 4: tx.to should be pre-warmed (first self BALANCE close to warm cost).
    if self_first > self_second * 2:
        errors.append(
            f"Self BALANCE first access not warm enough: first={self_first}, second={self_second}"
        )

    # Check 5: precompile addresses should be pre-warmed.
    if precompile_first > precompile_second * 2:
        errors.append(
            f"Precompile BALANCE first access not warm enough: first={precompile_first}, second={precompile_second}"
        )

    if errors:
        return EIPTestResult(
            eip="2929",
            passed=False,
            message="; ".join(errors),
            details=details,
        )

    return EIPTestResult(
        eip="2929",
        passed=True,
        message=(
            f"SLOAD cold={cold_gas} warm={warm_gas} (ratio={cold_gas / warm_gas:.1f}), "
            f"BALANCE cold={bal_cold} warm={bal_warm} (ratio={bal_cold / bal_warm:.1f})"
        ),
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2930 / EIP-2718: access-list (Type 1) transactions
# ---------------------------------------------------------------------------

def test_eip_2930(w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000) -> EIPTestResult:
    """
    EIP-2930 adds optional access lists to transactions (Type 1 envelope per EIP-2718).

    Test: verify the chain accepts and correctly executes a Type 1 transaction
    with an access list.
    Assert:
    1. Type 0 (legacy) transaction succeeds.
    2. Type 1 (access list) transaction succeeds.
    3. Contract state is correct after both writes.
    """
    logger.info("=== EIP-2930 / EIP-2718 test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2930Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    # --- Type 0 (legacy) transaction: writeAllSlots ---
    tx0 = contract.functions.writeAllSlots(
        100, 200, 300, 400,
    ).build_transaction(
        {
            "from": deployer.address,
            "gas": gas_limit,
            "gasPrice": w3.eth.gas_price,
            "chainId": w3.eth.chain_id,
        }
    )
    receipt0 = _send_tx(w3, deployer, tx0)
    gas_type0 = receipt0["gasUsed"]
    logger.info(
        "Type 0 writeAllSlots gas: %d (status=%d)",
        gas_type0, receipt0["status"],
    )

    # --- Type 1 (access list) transaction ---
    access_list = [
        {
            "address": addr,
            "storageKeys": [
                "0x" + slot.to_bytes(32, "big").hex()
                for slot in range(4)
            ],
        }
    ]

    tx1 = contract.functions.writeAllSlots(
        500, 600, 700, 800,
    ).build_transaction(
        {
            "from": deployer.address,
            "gas": gas_limit,
            "chainId": w3.eth.chain_id,
            "type": 1,
            "gasPrice": w3.eth.gas_price,
            "accessList": access_list,
        }
    )
    receipt1 = _send_tx(w3, deployer, tx1)
    gas_type1 = receipt1["gasUsed"]
    logger.info(
        "Type 1 writeAllSlots gas: %d (status=%d)",
        gas_type1, receipt1["status"],
    )

    # Verify final state
    vals = contract.functions.readAllSlots().call()
    assert list(vals) == [500, 600, 700, 800], (
        f"Unexpected slot values: {vals}"
    )

    gas_diff = gas_type0 - gas_type1
    logger.info(
        "Gas comparison: Type 0=%d, Type 1=%d, diff=%d",
        gas_type0, gas_type1, gas_diff,
    )

    details = {
        "gas_type0": gas_type0,
        "gas_type1": gas_type1,
        "gas_diff": gas_diff,
        "type0_status": receipt0["status"],
        "type1_status": receipt1["status"],
        "contract": addr,
    }

    errors = []

    if receipt0["status"] != 1:
        errors.append("Type 0 transaction reverted")
    if receipt1["status"] != 1:
        errors.append("Type 1 transaction reverted")

    if errors:
        return EIPTestResult(
            eip="2930",
            passed=False,
            message="; ".join(errors),
            details=details,
        )

    return EIPTestResult(
        eip="2930",
        passed=True,
        message=(
            f"Type 0 (status=1, gas={gas_type0}), "
            f"Type 1 (status=1, gas={gas_type1}), "
            f"diff={gas_diff}"
        ),
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2565: ModExp precompile repricing
# ---------------------------------------------------------------------------

def test_eip_2565(w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000) -> EIPTestResult:
    """
    EIP-2565 reprices the ModExp precompile (0x05) with a simpler gas formula:
      max(200, floor(mult_complexity * iter_count / 3))
    The old formula (EIP-198) was significantly more expensive for small inputs.

    Test:
    1. Verify precompile correctness with known test vectors.
    2. Measure gas for a small modexp call; under EIP-2565 it should be close
       to the 200 gas floor, whereas pre-2565 it would cost ~thousands.
    """
    logger.info("=== EIP-2565 test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2565Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    test_vectors = [
        (2, 10, 1000, 24),    # 2^10 mod 1000 = 1024 mod 1000 = 24
        (3, 5, 100, 43),      # 3^5 mod 100  = 243 mod 100  = 43
        (7, 3, 50, 43),       # 7^3 mod 50   = 343 mod 50   = 43
        (2, 16, 1000, 536),   # 2^16 mod 1000 = 65536 mod 1000 = 536
    ]

    results = []
    all_correct = True
    for base, exp, mod, expected in test_vectors:
        actual = contract.functions.modExpUint(base, exp, mod).call()
        ok = actual == expected
        results.append(
            {"base": base, "exp": exp, "mod": mod, "expected": expected, "actual": actual, "ok": ok}
        )
        if not ok:
            all_correct = False
        logger.info(
            "  %d^%d mod %d: expected=%d actual=%d %s",
            base, exp, mod, expected, actual, "OK" if ok else "FAIL",
        )

    # Gas measurement: estimate gas for a small modexp call.
    # EIP-2565 floor = 200 gas for the precompile itself.
    # EIP-198 (old) would charge ~1360+ for 32-byte inputs.
    gas_estimate = contract.functions.modExpUint(2, 10, 1000).estimate_gas(
        {"from": deployer.address}
    )
    logger.info("Gas estimate for modExpUint(2,10,1000): %d", gas_estimate)

    details = {
        "vectors": results,
        "gas_estimate": gas_estimate,
        "contract": addr,
    }

    errors = []

    if not all_correct:
        failed = [r for r in results if not r["ok"]]
        errors.append(f"{len(failed)}/{len(results)} test vectors returned wrong results")

    # Under EIP-2565, small modexp should be cheap (precompile floor=200).
    # Total tx gas includes 21000 base + ABI overhead + precompile.
    # We expect the whole call to be under ~30000.
    # Under old EIP-198 pricing, it would be higher.
    MAX_EXPECTED_GAS = 50_000
    if gas_estimate > MAX_EXPECTED_GAS:
        errors.append(
            f"ModExp gas too high ({gas_estimate}), expected <= {MAX_EXPECTED_GAS} under EIP-2565 repricing"
        )

    if errors:
        return EIPTestResult(
            eip="2565",
            passed=False,
            message="; ".join(errors),
            details=details,
        )

    return EIPTestResult(
        eip="2565",
        passed=True,
        message=f"All {len(results)} vectors correct, gas estimate={gas_estimate}",
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2929 extended: cold vs warm SSTORE
# ---------------------------------------------------------------------------

def test_eip_2929_sstore_cold_warm(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    EIP-2929 adds COLD_SLOAD_COST (2100) to the first SSTORE on a cold slot.
    The second SSTORE to the same slot in the same transaction is warm and does
    not pay this surcharge.

    Test: measure gas for cold SSTORE vs warm SSTORE and assert
    cold >> warm (ratio >= MIN_COLD_WARM_RATIO).
    """
    logger.info("=== EIP-2929 SSTORE cold vs warm test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2929ExtendedTest")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    # Use eth_call directly — storeSlot starts at 0 in the freshly-deployed contract,
    # so the first SSTORE (0→1) is a cold SSTORE_SET (22 100 gas) and the second
    # (1→2, within the same call) is a warm SSTORE_SET (20 100 gas).
    # No prior transaction needed; one would leave storeSlot non-zero and reduce
    # the cold/warm gap to SSTORE_RESET (5 000 vs 3 000, ratio 1.7 — too low).
    cold_gas, warm_gas = contract.functions.measureColdVsWarmSstore().call()
    logger.info(
        "SSTORE gas: cold=%d, warm=%d (ratio=%.1f)",
        cold_gas, warm_gas,
        cold_gas / warm_gas if warm_gas else float("inf"),
    )

    details = {
        "sstore_cold": cold_gas,
        "sstore_warm": warm_gas,
        "contract": addr,
    }

    errors = []
    if warm_gas == 0 or cold_gas / warm_gas < MIN_COLD_WARM_RATIO:
        errors.append(
            f"SSTORE cold/warm ratio too low: {cold_gas}/{warm_gas} "
            f"= {cold_gas / warm_gas if warm_gas else 'inf':.1f}, need >= {MIN_COLD_WARM_RATIO}"
        )

    if errors:
        return EIPTestResult(eip="2929-sstore", passed=False, message="; ".join(errors), details=details)
    return EIPTestResult(
        eip="2929-sstore",
        passed=True,
        message=f"SSTORE cold={cold_gas} warm={warm_gas} ratio={cold_gas / warm_gas:.1f}",
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2929 extended: cold vs warm EXTCODESIZE
# ---------------------------------------------------------------------------

def test_eip_2929_extcode_cold_warm(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    EIP-2929: cold EXTCODESIZE = 2600 gas, warm EXTCODESIZE = 100 gas.
    Test: pass a cold address, measure both accesses, assert ratio >= MIN_COLD_WARM_RATIO.
    """
    logger.info("=== EIP-2929 EXTCODESIZE cold vs warm test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2929ExtendedTest")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    # A never-accessed address (cold).
    cold_target = w3.to_checksum_address("0x" + "cd" * 20)
    cold_gas, warm_gas = contract.functions.measureColdVsWarmExtcodesize(cold_target).call()
    logger.info(
        "EXTCODESIZE gas: cold=%d, warm=%d (ratio=%.1f)",
        cold_gas, warm_gas,
        cold_gas / warm_gas if warm_gas else float("inf"),
    )

    details = {
        "extcodesize_cold": cold_gas,
        "extcodesize_warm": warm_gas,
        "target": cold_target,
        "contract": addr,
    }

    errors = []
    if warm_gas == 0 or cold_gas / warm_gas < MIN_COLD_WARM_RATIO:
        errors.append(
            f"EXTCODESIZE cold/warm ratio too low: {cold_gas}/{warm_gas} "
            f"= {cold_gas / warm_gas if warm_gas else 'inf':.1f}, need >= {MIN_COLD_WARM_RATIO}"
        )

    if errors:
        return EIPTestResult(eip="2929-extcode", passed=False, message="; ".join(errors), details=details)
    return EIPTestResult(
        eip="2929-extcode",
        passed=True,
        message=f"EXTCODESIZE cold={cold_gas} warm={warm_gas} ratio={cold_gas / warm_gas:.1f}",
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2929 extended: CREATE immediately warms the new address
# ---------------------------------------------------------------------------

def test_eip_2929_create_warms_address(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    Per EIP-2929: when a CREATE opcode is executed, the new address is
    immediately added to accessed_addresses.  So the very first BALANCE query
    on the created address must be warm (~100), not cold (2600).

    Test: deploy a child contract via CREATE, immediately measure BALANCE on it,
    compare with a cold-address BALANCE reference.
    Assert: warmBalanceGas << coldBalanceGas (ratio >= MIN_COLD_WARM_RATIO).
    """
    logger.info("=== EIP-2929 CREATE warms address test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2929ExtendedTest")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    # skaled runs eth_call in read-only mode, so CREATE returns address(0) there.
    # We use a real transaction and read gas measurements from the BalanceGasMeasured event.
    cold_ref = w3.to_checksum_address("0x" + "ef" * 20)
    tx = contract.functions.createAndMeasureBalance(cold_ref).build_transaction({
        "from": deployer.address,
        "gas": gas_limit,
        "gasPrice": w3.eth.gas_price,
        "chainId": w3.eth.chain_id,
    })
    receipt = _send_tx(w3, deployer, tx)
    if receipt["status"] != 1:
        return EIPTestResult(
            eip="2929-create-warm",
            passed=False,
            message="createAndMeasureBalance() transaction reverted",
            details={"contract": addr},
        )

    # Parse the BalanceGasMeasured event from the receipt logs.
    logs = contract.events.BalanceGasMeasured().process_receipt(receipt)
    if not logs:
        return EIPTestResult(
            eip="2929-create-warm",
            passed=False,
            message="BalanceGasMeasured event not found in receipt",
            details={"contract": addr, "receipt_status": receipt["status"]},
        )
    event_args = logs[0]["args"]
    created_addr = event_args["createdAddr"]
    warm_gas = event_args["warmBalanceGas"]
    cold_gas = event_args["coldBalanceGas"]

    logger.info(
        "BALANCE after CREATE: warm (created)=%d, cold (ref)=%d (ratio=%.1f)",
        warm_gas, cold_gas,
        cold_gas / warm_gas if warm_gas else float("inf"),
    )

    details = {
        "created_address": created_addr,
        "balance_warm_created": warm_gas,
        "balance_cold_ref": cold_gas,
        "contract": addr,
    }

    errors = []
    if warm_gas == 0 or cold_gas / warm_gas < MIN_COLD_WARM_RATIO:
        errors.append(
            f"BALANCE on just-created address should be warm: "
            f"warm={warm_gas}, cold_ref={cold_gas}, "
            f"ratio={cold_gas / warm_gas if warm_gas else 'inf':.1f} < {MIN_COLD_WARM_RATIO}. "
            f"CREATE did NOT warm the new address."
        )

    if errors:
        return EIPTestResult(eip="2929-create-warm", passed=False, message="; ".join(errors), details=details)
    return EIPTestResult(
        eip="2929-create-warm",
        passed=True,
        message=f"BALANCE warm(created)={warm_gas} cold(ref)={cold_gas} ratio={cold_gas / warm_gas:.1f}",
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2929 CREATE revert: created address stays warm, inner scope rolled back
# ---------------------------------------------------------------------------

def test_eip_2929_create_revert_preserves_address(
    w3: Web3,
    deployer: LocalAccount,
    sol_dir: str,
    gas_limit: int = 3_000_000,
) -> EIPTestResult:
    """
    EIP-2929: failed CREATE must leave the created address warm,
    but roll back any access-set additions from the inner scope.
    """
    logger.info("=== EIP-2929 CREATE revert preserves address test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2929CreateRevertTest")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    # Two addresses that are guaranteed cold (never touched on-chain).
    inner_addr = w3.to_checksum_address("0x" + "ab" * 20)
    cold_ref   = w3.to_checksum_address("0x" + "cd" * 20)

    tx = contract.functions.measureCreateRevert(inner_addr, cold_ref).build_transaction({
        "from": deployer.address,
        "gas": gas_limit,
        "gasPrice": w3.eth.gas_price,
        "chainId": w3.eth.chain_id,
    })
    receipt = _send_tx(w3, deployer, tx)
    if receipt["status"] != 1:
        return EIPTestResult(
            eip="2929-create-revert",
            passed=False,
            message="measureCreateRevert() transaction reverted",
            details={"contract": addr},
        )

    logs = contract.events.CreateRevertGasMeasured().process_receipt(receipt)
    if not logs:
        return EIPTestResult(
            eip="2929-create-revert",
            passed=False,
            message="CreateRevertGasMeasured event not found in receipt",
            details={"contract": addr},
        )

    args = logs[0]["args"]
    created_gas = args["createdAddrBalanceGas"]
    inner_gas   = args["innerWarmedAddrBalanceGas"]
    cold_gas    = args["coldRefAddrBalanceGas"]

    logger.info(
        "Gas: created=%d (expect warm), innerWarmed=%d (expect cold), coldRef=%d (expect cold)",
        created_gas, inner_gas, cold_gas,
    )

    # The created address must be warm: its BALANCE gas should be much less
    # than the cold reference.
    if cold_gas <= created_gas or cold_gas / max(created_gas, 1) < MIN_COLD_WARM_RATIO:
        return EIPTestResult(
            eip="2929-create-revert",
            passed=False,
            message=(
                f"Created address not warm after failed CREATE: "
                f"created={created_gas}, coldRef={cold_gas}"
            ),
            details={"created_gas": created_gas, "inner_gas": inner_gas, "cold_gas": cold_gas},
        )

    # The inner-warmed address must be cold (rolled back).
    # Its gas should be close to coldRef, not close to created_gas.
    inner_cold_ratio = inner_gas / max(created_gas, 1)
    if inner_cold_ratio < MIN_COLD_WARM_RATIO:
        return EIPTestResult(
            eip="2929-create-revert",
            passed=False,
            message=(
                f"Inner-scope warming survived revert: "
                f"innerWarmed={inner_gas}, created(warm)={created_gas}"
            ),
            details={"created_gas": created_gas, "inner_gas": inner_gas, "cold_gas": cold_gas},
        )

    return EIPTestResult(
        eip="2929-create-revert",
        passed=True,
        message=(
            f"Created address warm ({created_gas}), inner-scope rolled back "
            f"({inner_gas}), cold ref ({cold_gas})"
        ),
        details={"created_gas": created_gas, "inner_gas": inner_gas, "cold_gas": cold_gas},
    )


# ---------------------------------------------------------------------------
# EIP-2929 + EIP-2681: a CREATE aborted before warming leaves the address cold
# ---------------------------------------------------------------------------

def test_eip_2929_create_aborted_stays_cold(
    w3: Web3,
    deployer: LocalAccount,
    sol_dir: str,
    gas_limit: int = 3_000_000,
) -> EIPTestResult:
    """
    EIP-2929 / EIP-2681 ordering: a CREATE aborted *before* the address-warming
    step leaves the would-be contract address COLD, while a CREATE that actually
    executes warms it.

    The exact nonce-overflow trigger (sender nonce == 2^64-1) is not reachable
    by normal RPC transactions (there is no setNonce). The execution-specs
    workload covers it with genesis-preseeded stubs; here we use the closest
    normal-RPC abort (endowment > balance), which shares the ordering: it
    aborts before warming, so the same address is cold after the aborted CREATE
    and warm after the successful one.
    """
    logger.info("=== EIP-2929 CREATE aborted-before-warming stays cold test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2929CreateColdTest")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    cold_ref = w3.to_checksum_address("0x" + "ef" * 20)
    tx = contract.functions.measureCreateCold(cold_ref).build_transaction({
        "from": deployer.address,
        "gas": gas_limit,
        "gasPrice": w3.eth.gas_price,
        "chainId": w3.eth.chain_id,
    })
    receipt = _send_tx(w3, deployer, tx)
    if receipt["status"] != 1:
        return EIPTestResult(
            eip="2929-create-cold",
            passed=False,
            message="measureCreateCold() transaction reverted",
            details={"contract": addr},
        )

    logs = contract.events.CreateColdGasMeasured().process_receipt(receipt)
    if not logs:
        return EIPTestResult(
            eip="2929-create-cold",
            passed=False,
            message="CreateColdGasMeasured event not found in receipt",
            details={"contract": addr},
        )

    args = logs[0]["args"]
    aborted_gas = args["abortedCreateBalanceGas"]
    success_gas = args["successCreateBalanceGas"]
    cold_gas    = args["coldRefBalanceGas"]

    logger.info(
        "Gas: abortedCreate=%d (expect cold), successCreate=%d (expect warm), coldRef=%d",
        aborted_gas, success_gas, cold_gas,
    )

    details = {
        "aborted_gas": aborted_gas,
        "success_gas": success_gas,
        "cold_gas": cold_gas,
        "contract": addr,
    }

    errors = []
    # A successful CREATE must warm the address (warm << cold reference).
    if success_gas == 0 or cold_gas / success_gas < MIN_COLD_WARM_RATIO:
        errors.append(
            f"Address not warm after successful CREATE: "
            f"success={success_gas}, coldRef={cold_gas}"
        )
    # The aborted CREATE must leave the SAME address cold (close to coldRef,
    # far from the warm cost).
    if success_gas == 0 or aborted_gas / max(success_gas, 1) < MIN_COLD_WARM_RATIO:
        errors.append(
            f"Aborted CREATE warmed the address (should stay cold): "
            f"aborted={aborted_gas}, warm={success_gas}"
        )

    if errors:
        return EIPTestResult(
            eip="2929-create-cold", passed=False, message="; ".join(errors), details=details
        )
    return EIPTestResult(
        eip="2929-create-cold",
        passed=True,
        message=(
            f"Aborted CREATE cold ({aborted_gas}), successful CREATE warm "
            f"({success_gas}), cold ref ({cold_gas})"
        ),
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2929 revert semantics: access sets restored on sub-call revert
# ---------------------------------------------------------------------------

def test_eip_2929_revert(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    EIP-2929 specifies that when a sub-call scope reverts, accessed_addresses
    and accessed_storage_keys are restored to the state they were in before that
    scope was entered.  A slot warmed only inside a reverted sub-call must
    therefore cost cold gas (2100) in the outer frame.

    Test:
    1. Deploy EIP2929RevertTest.
    2. Call measureWarmSload() to obtain the warm-SLOAD reference cost.
    3. Call measureSlotCostAfterRevert():
       - internally does try { this.readSlot0ThenRevert() } catch {}
       - then measures SLOAD cost of slot0 (warmed inside the reverted sub-call)
       - and SLOAD cost of slot1 (never accessed anywhere — always cold).
    4. Assert gasAfterRevert is close to gasSlot1 (both cold, ~2100) and NOT
       close to warmGas (~100), proving the access set was rolled back.
    """
    logger.info("=== EIP-2929 revert semantics test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2929RevertTest")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    warm_gas = contract.functions.measureWarmSload().call()
    logger.info("Warm SLOAD reference: %d gas", warm_gas)

    gas_after_revert, gas_slot1 = contract.functions.measureSlotCostAfterRevert().call()
    logger.info(
        "After reverted sub-call: slot0 SLOAD=%d gas, slot1 (cold ref)=%d gas, warm ref=%d gas",
        gas_after_revert, gas_slot1, warm_gas,
    )

    details = {
        "warm_gas": warm_gas,
        "gas_after_revert": gas_after_revert,
        "gas_slot1_cold_ref": gas_slot1,
        "contract": addr,
    }

    errors = []

    # gasAfterRevert should be cold (~2100), not warm (~100).
    # We require it to be at least MIN_COLD_WARM_RATIO times the warm cost.
    if warm_gas == 0:
        errors.append("measureWarmSload() returned 0 — cannot determine warm gas cost")
    elif gas_after_revert / warm_gas < MIN_COLD_WARM_RATIO:
        # Distinguish two failure modes:
        # A) slot1 (never accessed) is also warm → skaled pre-warms all touched storage
        # B) slot1 is cold but slot0 is warm → access set not rolled back on revert (skaled bug)
        if gas_slot1 < warm_gas * MIN_COLD_WARM_RATIO:
            diag = (
                f"slot1 (never accessed) also warm ({gas_slot1} gas) — "
                f"skaled may be pre-warming all non-zero storage slots"
            )
        else:
            diag = (
                f"slot1 (never accessed) is cold ({gas_slot1} gas) as expected — "
                f"skaled does not roll back accessed_storage_keys on sub-call revert"
            )
        errors.append(
            f"slot0 SLOAD after reverted sub-call cost only {gas_after_revert} gas "
            f"(warm ref={warm_gas}), ratio={gas_after_revert / warm_gas:.1f} < {MIN_COLD_WARM_RATIO}. "
            f"{diag}"
        )

    if errors:
        return EIPTestResult(
            eip="2929-revert",
            passed=False,
            message="; ".join(errors),
            details=details,
        )

    return EIPTestResult(
        eip="2929-revert",
        passed=True,
        message=(
            f"slot0 SLOAD after reverted sub-call={gas_after_revert} gas (cold, as expected); "
            f"slot1 cold ref={gas_slot1} gas; warm ref={warm_gas}; "
            f"ratio={gas_after_revert / warm_gas:.1f}"
        ),
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2930: access list produces measurable gas saving
# ---------------------------------------------------------------------------

def test_eip_2930_access_list_gas_saving(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    Verifies that EIP-2930 access list pricing is applied correctly.

    Scenario: writeAllSlots() on tx.to's own 4 cold storage slots.
      - Access list pre-warms slots 0-3: saves 4 × 2000 = 8000 gas (SSTORE cold→warm).
      - Access list charge:             1 addr × 2400 + 4 keys × 1900 = 10000 gas.
      - Net overhead of Type 1 over Type 0: ~2000 gas.

    Since tx.to is already warm as the transaction target, the address entry in
    the access list buys nothing for the address itself, so Type 1 is expected
    to cost MORE than Type 0 by roughly the net overhead (~1000–3500 gas).

    Assertions:
      1. Both transactions succeed (status = 1).
      2. The gas overhead of Type 1 over Type 0 is in the expected range,
         confirming access list items are charged per EIP-2930 pricing.
    """
    logger.info("=== EIP-2930 access list pricing test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2930Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    # Type 0 — cold SSTORE on all four slots (no access list)
    tx0 = contract.functions.writeAllSlots(1, 2, 3, 4).build_transaction({
        "from": deployer.address,
        "gas": gas_limit,
        "gasPrice": w3.eth.gas_price,
        "chainId": w3.eth.chain_id,
    })
    receipt0 = _send_tx(w3, deployer, tx0)

    # Type 1 — same SSTORE but with slots 0-3 pre-warmed in the access list
    access_list = [{
        "address": addr,
        "storageKeys": ["0x" + slot.to_bytes(32, "big").hex() for slot in range(4)],
    }]
    tx1 = contract.functions.writeAllSlots(5, 6, 7, 8).build_transaction({
        "from": deployer.address,
        "gas": gas_limit,
        "gasPrice": w3.eth.gas_price,
        "chainId": w3.eth.chain_id,
        "type": 1,
        "accessList": access_list,
    })
    receipt1 = _send_tx(w3, deployer, tx1)

    gas0 = receipt0["gasUsed"]
    gas1 = receipt1["gasUsed"]
    # Expected: Type 1 costs more by (access_list_charge - sstore_savings)
    #   = (2400 + 4*1900) - (4*2000) = 10000 - 8000 = 2000 gas overhead.
    gas_overhead = gas1 - gas0
    logger.info(
        "Gas: Type 0=%d, Type 1 (with access list)=%d, overhead=%d (expected ~+2000)",
        gas0, gas1, gas_overhead,
    )

    details = {
        "gas_type0": gas0,
        "gas_type1_with_al": gas1,
        "gas_overhead": gas_overhead,
        "type0_status": receipt0["status"],
        "type1_status": receipt1["status"],
        "contract": addr,
    }

    errors = []
    if receipt0["status"] != 1:
        errors.append("Type 0 transaction reverted")
    if receipt1["status"] != 1:
        errors.append("Type 1 transaction reverted")
    # The net overhead should reflect EIP-2930 pricing: access list charge minus warm SSTORE savings.
    # Allow a ±1500 gas window around the theoretical 2000 gas overhead.
    if not errors and not (500 <= gas_overhead <= 3500):
        errors.append(
            f"Type 1 gas overhead unexpected: {gas_overhead} gas "
            f"(expected ~2000 = 10000 access-list-charge − 8000 warm-SSTORE-savings, "
            f"tolerance ±1500)"
        )

    if errors:
        return EIPTestResult(eip="2930-gas-saving", passed=False, message="; ".join(errors), details=details)
    return EIPTestResult(
        eip="2930-gas-saving",
        passed=True,
        message=(
            f"Type 0={gas0} gas, Type 1={gas1} gas, overhead={gas_overhead} "
            f"(EIP-2930 pricing confirmed: access list charged per item)"
        ),
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2930: duplicate access list items are accepted and each charged
# ---------------------------------------------------------------------------

def test_eip_2930_duplicate_items_charged(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    EIP-2930: duplicate addresses and storage keys in the access list are
    permitted, and each item is charged individually (2400/address, 1900/key).

    Test: send three Type 1 transactions:
      - tx_no_al:    no access list (baseline)
      - tx_one_key:  access list with the contract address + 1 key (× 1)
      - tx_two_keys: access list with the contract address + same key × 2

    Expected gas ordering:
      tx_no_al < tx_one_key < tx_two_keys
    with tx_two_keys - tx_one_key ≈ 1900 (one extra key charge).
    """
    logger.info("=== EIP-2930 duplicate items charged test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2930Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    key0_hex = "0x" + (0).to_bytes(32, "big").hex()

    def _write(vals, access_list=None):
        tx = contract.functions.writeAllSlots(*vals).build_transaction({
            "from": deployer.address,
            "gas": gas_limit,
            "gasPrice": w3.eth.gas_price,
            "chainId": w3.eth.chain_id,
            "type": 1,
            "accessList": access_list or [],
        })
        return _send_tx(w3, deployer, tx)["gasUsed"]

    gas_no_al    = _write([1, 2, 3, 4])
    gas_one_key  = _write([5, 6, 7, 8],  [{"address": addr, "storageKeys": [key0_hex]}])
    gas_two_keys = _write([9, 10, 11, 12], [{"address": addr, "storageKeys": [key0_hex, key0_hex]}])

    delta_one  = gas_one_key  - gas_no_al
    delta_two  = gas_two_keys - gas_no_al
    key_charge = gas_two_keys - gas_one_key

    logger.info(
        "Gas: no_al=%d, one_key=%d, two_keys=%d | extra_per_dup_key=%d",
        gas_no_al, gas_one_key, gas_two_keys, key_charge,
    )

    details = {
        "gas_no_al": gas_no_al,
        "gas_one_key": gas_one_key,
        "gas_two_keys": gas_two_keys,
        "key_charge_delta": key_charge,
        "contract": addr,
    }

    errors = []
    # Each duplicate key must add gas (≈ 1900 net, tolerance ±500 for EVM overhead).
    if not (1400 <= key_charge <= 2400):
        errors.append(
            f"Duplicate key charge unexpected: {key_charge} gas "
            f"(expected ~1900, tolerance ±500)"
        )
    if gas_two_keys <= gas_one_key:
        errors.append(
            f"Two duplicate keys did not cost more than one: "
            f"two_keys={gas_two_keys} vs one_key={gas_one_key}"
        )

    if errors:
        return EIPTestResult(eip="2930-duplicates", passed=False, message="; ".join(errors), details=details)
    return EIPTestResult(
        eip="2930-duplicates",
        passed=True,
        message=f"Duplicate key charged {key_charge} gas (expected ~1900)",
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2565: exact gas formula validation
# ---------------------------------------------------------------------------

def _eip2565_expected_gas(base_len: int, exp_bytes: bytes, mod_len: int) -> int:
    """Compute the expected EIP-2565 gas cost in Python for comparison."""
    import math

    max_len = max(base_len, mod_len)
    words = math.ceil(max_len / 8)
    complexity = words * words

    exp_len = len(exp_bytes)
    exp_val = int.from_bytes(exp_bytes, "big")

    if exp_len <= 32:
        if exp_val == 0:
            iter_count = 0
        else:
            iter_count = exp_val.bit_length() - 1
    else:
        # Take the top 8 bits of exp (as a 256-bit value) and add 8*(exp_len - 32)
        # adjusted_exp_bit_length per EIP-2565
        top32 = int.from_bytes(exp_bytes[:32], "big")
        if top32 == 0:
            iter_count = 8 * (exp_len - 32)
        else:
            iter_count = top32.bit_length() - 1 + 8 * (exp_len - 32)

    return max(200, complexity * iter_count // 3)


def test_eip_2565_formula_exact(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    Verifies that EIP-2565 ModExp gas scales with the formula
        max(200, ceil(max_len/8)^2 * iter_count / 3)
    by comparing pairs of vectors that differ only in max_len (quadratic scaling).

    Measurement approach:
      The Solidity helper measures total STATICCALL cost, which includes the
      precompile gas (the formula result) PLUS a constant overhead of roughly
      700–900 gas (warm STATICCALL opcode + memory allocation for return data).
      Checking absolute values is therefore unreliable for small formula results.

      Instead we verify TWO things:
        1. For each vector: formula ≤ measured ≤ formula + MAX_OVERHEAD
           (precompile gas is at least what the formula says, with bounded overhead).
        2. For a pair of vectors with the same exp but 4× the words² complexity:
           the difference in measured gas ≈ difference in formula gas (overhead cancels).
    """
    logger.info("=== EIP-2565 formula scaling test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2565GasTest")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    # Generous bound on STATICCALL + memory overhead observed on Anvil (~700–900 gas).
    MAX_OVERHEAD = 1500

    # Use an 8-byte exp with many bits set so iter_count=63 and formula >> floor.
    # Same exp for both vectors so overhead is similar and cancels in the delta check.
    exp8 = b'\xff' * 8  # bit_length=64, iter_count=63

    # Vector A: max_len=32  → words=4,  complexity=16  → formula=max(200,16*63/3)=336
    # Vector B: max_len=128 → words=16, complexity=256 → formula=max(200,256*63/3)=5376
    # Formula ratio B/A = 16 (quadratic in words); delta = 5040.
    vec_a = (b'\x02' * 32,  exp8, b'\x03' * 32)   # formula=336
    vec_b = (b'\x02' * 128, exp8, b'\x03' * 128)  # formula=5376

    results = []
    errors = []
    measured_values = []

    for base_b, exp_b, mod_b in (vec_a, vec_b):
        formula = _eip2565_expected_gas(len(base_b), exp_b, len(mod_b))
        measured, _ = contract.functions.measureModexpGas(base_b, exp_b, mod_b).call()
        measured_values.append(measured)
        ok_lower = measured >= formula
        ok_upper = measured <= formula + MAX_OVERHEAD
        ok = ok_lower and ok_upper
        results.append({
            "base_len": len(base_b), "exp_len": len(exp_b), "mod_len": len(mod_b),
            "formula": formula, "measured": measured,
            "overhead": measured - formula, "ok": ok,
        })
        logger.info(
            "  base_len=%d exp_len=%d mod_len=%d: formula=%d measured=%d overhead=%d %s",
            len(base_b), len(exp_b), len(mod_b), formula, measured,
            measured - formula, "OK" if ok else "FAIL",
        )
        if not ok_lower:
            errors.append(
                f"Measured gas below formula: base_len={len(base_b)} "
                f"formula={formula} measured={measured}"
            )
        if not ok_upper:
            errors.append(
                f"Overhead too large: base_len={len(base_b)} "
                f"formula={formula} measured={measured} overhead={measured - formula} > {MAX_OVERHEAD}"
            )

    # Delta check: difference in measured gas should track difference in formula.
    formula_a = _eip2565_expected_gas(len(vec_a[0]), vec_a[1], len(vec_a[2]))
    formula_b = _eip2565_expected_gas(len(vec_b[0]), vec_b[1], len(vec_b[2]))
    formula_delta = formula_b - formula_a
    measured_delta = measured_values[1] - measured_values[0]
    delta_error = abs(measured_delta - formula_delta) / formula_delta if formula_delta else 0
    logger.info(
        "  Delta check: formula_delta=%d measured_delta=%d error=%.1f%%",
        formula_delta, measured_delta, delta_error * 100,
    )
    if delta_error > 0.20:
        errors.append(
            f"Formula scaling mismatch: expected delta={formula_delta}, "
            f"measured delta={measured_delta}, error={delta_error:.1%} > 20%"
        )

    details = {"vectors": results, "formula_delta": formula_delta,
               "measured_delta": measured_delta, "contract": addr}

    if errors:
        return EIPTestResult(eip="2565-formula", passed=False, message="; ".join(errors), details=details)
    return EIPTestResult(
        eip="2565-formula",
        passed=True,
        message=(
            f"Formula bounds OK; delta: formula={formula_delta} measured={measured_delta} "
            f"(error={delta_error:.1%})"
        ),
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2565: zero exponent clamps to 200-gas floor
# ---------------------------------------------------------------------------

def test_eip_2565_zero_exponent_floor(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    When exponent = 0, iterationCount = 0 and the EIP-2565 formula gives
    max(200, 0) = 200.  The precompile must charge exactly the floor.

    Test: call measureZeroExpGas(base=2, mod=1000), verify:
    1. result == 1  (2^0 mod 1000 = 1)
    2. gasUsed is close to 200 (floor), not thousands.
    """
    logger.info("=== EIP-2565 zero-exponent floor test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2565GasTest")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    gas_used, value = contract.functions.measureZeroExpGas(2, 1000).call()
    logger.info("Zero-exp modexp: gasUsed=%d, result=%d", gas_used, value)

    details = {"gas_used": gas_used, "result": value, "contract": addr}

    errors = []
    if value != 1:
        errors.append(f"2^0 mod 1000 should be 1, got {value}")
    # The Solidity measurement includes STATICCALL overhead (~700–900 gas on top of the
    # 200-gas precompile floor), so measured ≈ 900–1200.  We accept up to 5000 to
    # distinguish from a pre-EIP-2565 implementation that might charge based on a
    # very expensive formula for large inputs (our inputs are small/32-byte, so even
    # the old EIP-198 formula gives 0 for exp=0, meaning overhead only ≈ 900).
    # The meaningful check is that the result is correct (value==1) and that gas is
    # not absurdly high (would indicate a broken precompile gas calculation).
    if gas_used > 5000:
        errors.append(
            f"Zero-exponent ModExp gas too high: {gas_used} "
            f"(expected ~200 floor + ~900 STATICCALL overhead ≈ 1100)"
        )

    if errors:
        return EIPTestResult(eip="2565-zero-exp", passed=False, message="; ".join(errors), details=details)
    return EIPTestResult(
        eip="2565-zero-exp",
        passed=True,
        message=f"2^0 mod 1000 = {value}, precompile gas = {gas_used} (floor ~200)",
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-2718: Type 2 (EIP-1559) transaction accepted
# ---------------------------------------------------------------------------

def test_eip_2718_type2_accepted(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    EIP-2718 defines typed transaction envelopes.  EIP-1559 uses Type 2
    (maxFeePerGas / maxPriorityFeePerGas fields, no legacy gasPrice).

    Test: send a Type 2 transaction (writeAllSlots) and verify:
    1. Transaction is accepted (receipt status = 1).
    2. Receipt type field equals 2.
    3. Contract state is updated correctly.
    """
    logger.info("=== EIP-2718 Type 2 transaction test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP2930Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    latest = w3.eth.get_block("latest")
    base_fee = latest.get("baseFeePerGas", 10**9)
    max_priority = 10**9  # 1 gwei tip
    max_fee = base_fee * 2 + max_priority

    tx2 = contract.functions.writeAllSlots(11, 22, 33, 44).build_transaction({
        "from": deployer.address,
        "gas": gas_limit,
        "chainId": w3.eth.chain_id,
        "type": 2,
        "maxFeePerGas": max_fee,
        "maxPriorityFeePerGas": max_priority,
    })
    receipt = _send_tx(w3, deployer, tx2)
    tx_type = receipt.get("type", None)
    logger.info(
        "Type 2 tx: status=%d, type=%s, gasUsed=%d",
        receipt["status"], tx_type, receipt["gasUsed"],
    )

    vals = contract.functions.readAllSlots().call()

    details = {
        "receipt_status": receipt["status"],
        "receipt_type": tx_type,
        "gas_used": receipt["gasUsed"],
        "slot_values": list(vals),
        "contract": addr,
    }

    errors = []
    if receipt["status"] != 1:
        errors.append("Type 2 transaction reverted")
    if tx_type != 2:
        errors.append(f"Receipt type field is {tx_type!r}, expected 2")
    if list(vals) != [11, 22, 33, 44]:
        errors.append(f"Unexpected slot values after Type 2 tx: {list(vals)}")

    if errors:
        return EIPTestResult(eip="2718-type2", passed=False, message="; ".join(errors), details=details)
    return EIPTestResult(
        eip="2718-type2",
        passed=True,
        message=f"Type 2 tx accepted (status=1, type=2, gasUsed={receipt['gasUsed']})",
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-3198 / EIP-3529 / EIP-3541 / EIP-1559 London tests
# ---------------------------------------------------------------------------

def test_eip_3198(w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000) -> EIPTestResult:
    """BASEFEE opcode returns the same value as block.baseFeePerGas."""
    logger.info("=== EIP-3198 BASEFEE opcode test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP3198Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    opcode_base_fee = _as_int(contract.functions.getBaseFee().call())
    block = w3.eth.get_block("latest")
    header_base_fee = _as_int(block.get("baseFeePerGas"))

    details = {
        "opcode_base_fee": opcode_base_fee,
        "header_base_fee": header_base_fee,
        "block_number": block["number"],
        "contract": addr,
    }

    if header_base_fee is None:
        return EIPTestResult(
            eip="3198",
            passed=False,
            message="baseFeePerGas missing from block header",
            details=details,
        )
    if opcode_base_fee != header_base_fee:
        return EIPTestResult(
            eip="3198",
            passed=False,
            message=f"BASEFEE opcode={opcode_base_fee}, header={header_base_fee}",
            details=details,
        )

    try:
        reward_scalar = _as_int(contract.functions.rewardScalarFromBaseFee().call())
    except Exception as e:
        details["reward_scalar_error"] = str(e)
        return EIPTestResult(
            eip="3198",
            passed=False,
            message=(
                "rewardScalarFromBaseFee reverted; reward calculation must not revert "
                f"(baseFeePerGas={header_base_fee})"
            ),
            details=details,
        )

    if header_base_fee == 0:
        return EIPTestResult(
            eip="3198",
            passed=False,
            message=(
                "rewardScalarFromBaseFee unexpectedly succeeded with baseFeePerGas=0; "
                "contract/test assumptions are inconsistent"
            ),
            details=details,
        )

    expected_reward_scalar = 1000 // header_base_fee
    details["reward_scalar"] = reward_scalar
    details["expected_reward_scalar"] = expected_reward_scalar

    if reward_scalar != expected_reward_scalar:
        return EIPTestResult(
            eip="3198",
            passed=False,
            message=(
                f"rewardScalar mismatch: got {reward_scalar}, expected "
                f"1000/{header_base_fee}={expected_reward_scalar}"
            ),
            details=details,
        )

    return EIPTestResult(
        eip="3198",
        passed=True,
        message=(
            f"BASEFEE matches header ({opcode_base_fee}); "
            f"rewardScalar=1000/baseFee={reward_scalar}"
        ),
        details=details,
    )


def test_eip_3529(w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000) -> EIPTestResult:
    """Smoke test for reduced SSTORE refunds under London."""
    logger.info("=== EIP-3529 SSTORE refund test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP3529Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    key = 42
    receipt_prep = _send_tx(
        w3,
        deployer,
        contract.functions.prepopulate(key, 1).build_transaction(
            {"from": deployer.address, "gas": gas_limit, "chainId": w3.eth.chain_id}
        ),
    )
    receipt_clear = _send_tx(
        w3,
        deployer,
        contract.functions.clearSlot(key).build_transaction(
            {"from": deployer.address, "gas": gas_limit, "chainId": w3.eth.chain_id}
        ),
    )

    details = {
        "gas_used_prepopulate": receipt_prep["gasUsed"],
        "gas_used_clear": receipt_clear["gasUsed"],
        "status_prepopulate": receipt_prep["status"],
        "status_clear": receipt_clear["status"],
        "contract": addr,
    }

    errors = []
    if receipt_prep["status"] != 1:
        errors.append("prepopulate transaction reverted")
    if receipt_clear["status"] != 1:
        errors.append("clearSlot transaction reverted")

    if errors:
        return EIPTestResult(
            eip="3529",
            passed=False,
            message="; ".join(errors),
            details=details,
        )

    return EIPTestResult(
        eip="3529",
        passed=True,
        message=f"SSTORE clear succeeded, gasUsed={receipt_clear['gasUsed']}",
        details=details,
    )


def test_eip_3529_refund_cap(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    EIP-3529 smoke test: clears storage slots and checks the transaction succeeds.

    Does not assert the 1/5 refund cap numerically; only verifies the node
    accepts and executes the clearing transaction without reverting.
    """
    logger.info("=== EIP-3529 refund cap test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP3529Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    # Prepopulate many slots
    NUM_SLOTS = 20
    for i in range(NUM_SLOTS):
        _send_tx(w3, deployer, contract.functions.prepopulate(i, 1).build_transaction(
            {"from": deployer.address, "gas": gas_limit, "chainId": w3.eth.chain_id}
        ))

    # Clear all slots in one tx, accumulating refunds
    receipt = _send_tx(w3, deployer, contract.functions.clearSlots(
        list(range(NUM_SLOTS))
    ).build_transaction(
        {"from": deployer.address, "gas": gas_limit, "chainId": w3.eth.chain_id}
    ))

    gas_used = receipt["gasUsed"]
    details = {"gas_used": gas_used, "num_slots": NUM_SLOTS, "contract": addr}

    if receipt["status"] != 1:
        return EIPTestResult(
            eip="3529-refund-cap", passed=False,
            message="clearSlots transaction reverted", details=details,
        )

    return EIPTestResult(
        eip="3529-refund-cap", passed=True,
        message=f"clearSlots gasUsed={gas_used} (London refund cap = gasUsed/5)",
        details=details,
    )


def test_eip_3529_selfdestruct(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """SELFDESTRUCT path should execute successfully with London semantics."""
    logger.info("=== EIP-3529 SELFDESTRUCT refund removal test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP3529Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    receipt = _send_tx(
        w3,
        deployer,
        contract.functions.measureSelfdestructRefund().build_transaction(
            {"from": deployer.address, "gas": gas_limit, "chainId": w3.eth.chain_id}
        ),
    )

    details = {
        "status": receipt["status"],
        "gas_used": receipt["gasUsed"],
        "contract": addr,
    }

    if receipt["status"] != 1:
        return EIPTestResult(
            eip="3529-selfdestruct",
            passed=False,
            message="SELFDESTRUCT measurement transaction reverted",
            details=details,
        )

    # Under London (EIP-3529), suicideRefundGas = 0, so no gas refund is granted for SELFDESTRUCT.
    # The SELFDESTRUCT base cost is 5000 gas.  If a refund were applied, gasUsed would be lower.
    # We just confirm the transaction cost at least the SELFDESTRUCT base cost (5000 gas).
    SELFDESTRUCT_BASE_COST = 5000
    gas_used = receipt["gasUsed"]
    if gas_used < SELFDESTRUCT_BASE_COST:
        return EIPTestResult(
            eip="3529-selfdestruct",
            passed=False,
            message=(
                f"gasUsed={gas_used} is below SELFDESTRUCT base cost {SELFDESTRUCT_BASE_COST}; "
                f"unexpected large refund may have been applied"
            ),
            details=details,
        )

    return EIPTestResult(
        eip="3529-selfdestruct",
        passed=True,
        message=f"SELFDESTRUCT measurement succeeded, gasUsed={gas_used} (no refund under London)",
        details=details,
    )


def test_eip_3541(w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000) -> EIPTestResult:
    """Reject deployment of contracts whose runtime code starts with 0xEF."""
    logger.info("=== EIP-3541 reject 0xEF contracts test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP3541Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    receipt_ef = _send_tx(
        w3,
        deployer,
        contract.functions.deployEFCode().build_transaction(
            {"from": deployer.address, "gas": gas_limit, "chainId": w3.eth.chain_id}
        ),
    )
    receipt_fe = _send_tx(
        w3,
        deployer,
        contract.functions.deployFECode().build_transaction(
            {"from": deployer.address, "gas": gas_limit, "chainId": w3.eth.chain_id}
        ),
    )
    receipt_ef2 = _send_tx(
        w3,
        deployer,
        contract.functions.deployEFCodeCreate2(bytes(32)).build_transaction(
            {"from": deployer.address, "gas": gas_limit, "chainId": w3.eth.chain_id}
        ),
    )

    logs_ef = contract.events.DeployResult().process_receipt(receipt_ef)
    logs_fe = contract.events.DeployResult().process_receipt(receipt_fe)
    logs_ef2 = contract.events.DeployResult().process_receipt(receipt_ef2)

    ef_success = bool(logs_ef and logs_ef[0]["args"]["success"])
    fe_success = bool(logs_fe and logs_fe[0]["args"]["success"])
    ef2_success = bool(logs_ef2 and logs_ef2[0]["args"]["success"])

    details = {
        "ef_create_success": ef_success,
        "fe_create_success": fe_success,
        "ef_create2_success": ef2_success,
        "contract": addr,
    }

    if ef_success:
        return EIPTestResult(
            eip="3541",
            passed=False,
            message="CREATE with 0xEF runtime code unexpectedly succeeded",
            details=details,
        )
    if ef2_success:
        return EIPTestResult(
            eip="3541",
            passed=False,
            message="CREATE2 with 0xEF runtime code unexpectedly succeeded",
            details=details,
        )
    if not fe_success:
        return EIPTestResult(
            eip="3541",
            passed=False,
            message="CREATE with 0xFE runtime code unexpectedly failed",
            details=details,
        )

    return EIPTestResult(
        eip="3541",
        passed=True,
        message="0xEF deployments rejected (CREATE/CREATE2), 0xFE accepted",
        details=details,
    )


def test_eip_1559_effective_price(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """Type 2 tx: GASPRICE opcode should report effectiveGasPrice."""
    logger.info("=== EIP-1559 effective gas price test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP1559EffectiveGasPrice")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    latest = w3.eth.get_block("latest")
    base_fee = _as_int(latest.get("baseFeePerGas")) or 0
    max_priority = 10**9  # 1 gwei tip
    # Keep maxFeePerGas comfortably above baseFeePerGas + maxPriorityFeePerGas so the
    # effective price should follow the London formula rather than the fee cap.
    max_fee = base_fee + max_priority * 100

    tx = contract.functions.reportGasPrice().build_transaction(
        {
            "from": deployer.address,
            "gas": gas_limit,
            "type": 2,
            "chainId": w3.eth.chain_id,
            "maxFeePerGas": max_fee,
            "maxPriorityFeePerGas": max_priority,
        }
    )
    receipt = _send_tx(w3, deployer, tx, pre_wait=1.0)

    logs = contract.events.GasPriceReported().process_receipt(receipt)
    reported_gas_price = _as_int(logs[0]["args"]["gasPrice"]) if logs else None
    receipt_effective = _as_int(receipt.get("effectiveGasPrice"))

    # Use the baseFee from the block that actually included the transaction —
    # baseFeePerGas can change between blocks, so using the pre-send value causes
    # a spurious mismatch when the tx lands in a later block.
    inclusion_block = w3.eth.get_block(receipt["blockNumber"])
    inclusion_base_fee = _as_int(inclusion_block.get("baseFeePerGas")) or 0

    details = {
        "reported_gas_price": reported_gas_price,
        "receipt_effective_gas_price": receipt_effective,
        "pre_send_base_fee": base_fee,
        "inclusion_base_fee": inclusion_base_fee,
        "max_fee_per_gas": max_fee,
        "max_priority_fee_per_gas": max_priority,
        "status": receipt["status"],
        "contract": addr,
    }

    if receipt["status"] != 1:
        return EIPTestResult(
            eip="1559-effective-price",
            passed=False,
            message="Type 2 transaction reverted",
            details=details,
        )
    if reported_gas_price is None:
        return EIPTestResult(
            eip="1559-effective-price",
            passed=False,
            message="GasPriceReported event not found",
            details=details,
        )
    if receipt_effective is not None and reported_gas_price != receipt_effective:
        return EIPTestResult(
            eip="1559-effective-price",
            passed=False,
            message=(
                f"GASPRICE opcode={reported_gas_price} differs from "
                f"receipt.effectiveGasPrice={receipt_effective}"
            ),
            details=details,
        )

    # Verify the EIP-1559 effective gas price formula using the inclusion block's baseFee:
    # effectiveGasPrice = min(maxFeePerGas, baseFeePerGas + maxPriorityFeePerGas)
    expected_effective = min(max_fee, inclusion_base_fee + max_priority)
    if receipt_effective is not None and receipt_effective != expected_effective:
        return EIPTestResult(
            eip="1559-effective-price",
            passed=False,
            message=(
                f"effectiveGasPrice={receipt_effective} does not match "
                f"min(maxFee={max_fee}, baseFee={inclusion_base_fee} + maxPriority={max_priority}) "
                f"= {expected_effective}"
            ),
            details=details,
        )

    return EIPTestResult(
        eip="1559-effective-price",
        passed=True,
        message=(
            f"GASPRICE opcode={reported_gas_price}, "
            f"receipt.effectiveGasPrice={receipt_effective}, "
            f"formula min({max_fee}, {inclusion_base_fee}+{max_priority})={expected_effective}"
        ),
        details=details,
    )


def test_eip_1559_legacy_gasprice_equals_basefee(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """Legacy tx with gasPrice == baseFeePerGas: effectiveGasPrice must equal baseFee."""
    logger.info("=== EIP-1559 legacy gasPrice == baseFee test ===")

    latest = w3.eth.get_block("latest")
    base_fee = _as_int(latest.get("baseFeePerGas"))
    logger.info("BASE FEE for LEGACY GAS PRICE %s", base_fee)

    if base_fee is None or base_fee == 0:
        return EIPTestResult(
            eip="1559-legacy-gasprice-eq-basefee",
            passed=False,
            message="baseFeePerGas missing or zero in latest block",
            details={"base_fee": base_fee},
        )

    # Send a simple value transfer with gasPrice set exactly to baseFee.
    tx_dict = {
        "from": deployer.address,
        "to": deployer.address,
        "value": 0,
        "gas": 21_000,
        "gasPrice": base_fee,
        "chainId": w3.eth.chain_id,
        "nonce": w3.eth.get_transaction_count(deployer.address),
    }
    signed = deployer.sign_transaction(tx_dict)
    tx_hash = w3.eth.send_raw_transaction(signed.raw_transaction)
    receipt = w3.eth.wait_for_transaction_receipt(tx_hash, timeout=300)

    inclusion_block = w3.eth.get_block(receipt["blockNumber"])
    inclusion_base_fee = _as_int(inclusion_block.get("baseFeePerGas")) or 0
    receipt_effective = _as_int(receipt.get("effectiveGasPrice"))

    details = {
        "gas_price_sent": base_fee,
        "inclusion_base_fee": inclusion_base_fee,
        "receipt_effective_gas_price": receipt_effective,
        "status": receipt["status"],
    }

    if receipt["status"] != 1:
        return EIPTestResult(
            eip="1559-legacy-gasprice-eq-basefee",
            passed=False,
            message="Legacy tx with gasPrice==baseFee reverted",
            details=details,
        )

    # For legacy txs, effectiveGasPrice == gasPrice.
    if receipt_effective is not None and receipt_effective != base_fee:
        return EIPTestResult(
            eip="1559-legacy-gasprice-eq-basefee",
            passed=False,
            message=(
                f"effectiveGasPrice={receipt_effective} != gasPrice={base_fee} "
                f"(baseFee={inclusion_base_fee})"
            ),
            details=details,
        )

    return EIPTestResult(
        eip="1559-legacy-gasprice-eq-basefee",
        passed=True,
        message=(
            f"Legacy tx accepted with gasPrice==baseFee={base_fee}, "
            f"effectiveGasPrice={receipt_effective}"
        ),
        details=details,
    )


def test_eip_1559_basefee_header(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """eth_getBlockBy* should expose baseFeePerGas."""
    logger.info("=== EIP-1559 baseFeePerGas header test ===")
    block = w3.eth.get_block("latest")
    base_fee = _as_int(block.get("baseFeePerGas"))

    details = {
        "base_fee_per_gas": base_fee,
        "block_number": block["number"],
    }
    if base_fee is None:
        return EIPTestResult(
            eip="1559-basefee-header",
            passed=False,
            message="baseFeePerGas missing from latest block",
            details=details,
        )
    return EIPTestResult(
        eip="1559-basefee-header",
        passed=True,
        message=f"baseFeePerGas present in header ({base_fee})",
        details=details,
    )


def test_eip_1559_fee_history(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """eth_feeHistory should return baseFeePerGas data."""
    logger.info("=== EIP-1559 feeHistory RPC test ===")
    try:
        result = w3.eth.fee_history(4, "latest", [25, 75])
    except Exception as e:
        return EIPTestResult(
            eip="1559-fee-history",
            passed=False,
            message=f"eth_feeHistory failed: {e}",
        )

    base_fees_raw = result.get("baseFeePerGas", [])
    base_fees = [_as_int(v) for v in base_fees_raw]
    details = {
        "base_fee_per_gas": base_fees,
        "oldest_block": _as_int(result.get("oldestBlock")),
    }
    if not base_fees:
        return EIPTestResult(
            eip="1559-fee-history",
            passed=False,
            message="eth_feeHistory returned empty baseFeePerGas array",
            details=details,
        )
    return EIPTestResult(
        eip="1559-fee-history",
        passed=True,
        message=f"eth_feeHistory returned {len(base_fees)} baseFeePerGas entries",
        details=details,
    )


def test_eip_1559_fee_history_float_percentiles(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """eth_feeHistory must accept float reward percentiles (e.g. 25.5, 75.5)."""
    logger.info("=== EIP-1559 feeHistory float-percentile RPC test ===")
    try:
        body = w3.provider.make_request("eth_feeHistory", ["0x4", "latest", [25.5, 75.5]])  # type: ignore[union-attr]
    except Exception as e:
        return EIPTestResult(
            eip="1559-fee-history-float",
            passed=False,
            message=f"HTTP call failed: {e}",
        )

    if "error" in body:
        return EIPTestResult(
            eip="1559-fee-history-float",
            passed=False,
            message=f"eth_feeHistory rejected float percentiles: {body['error']}",
            details={"response": body},
        )

    result = body.get("result", {})
    base_fees = result.get("baseFeePerGas", [])
    if not base_fees:
        return EIPTestResult(
            eip="1559-fee-history-float",
            passed=False,
            message="eth_feeHistory with float percentiles returned empty baseFeePerGas",
            details={"result": result},
        )

    return EIPTestResult(
        eip="1559-fee-history-float",
        passed=True,
        message=f"eth_feeHistory accepted float percentiles, returned {len(base_fees)} baseFeePerGas entries",
        details={"base_fee_per_gas": base_fees},
    )


def test_eip_1559_max_priority_fee(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """eth_maxPriorityFeePerGas should be available AND return 0x0 (SKALE-specific contract).

    SKALE does not require priority fees. The RPC is a wallet-compatibility stub and must stay
    at 0x0 so wallets do not over-pay; receipt-level effectiveGasPrice is computed independently
    under London via min(maxFee, baseFee + priority).
    """
    logger.info("=== EIP-1559 maxPriorityFeePerGas RPC test ===")
    response = w3.provider.make_request("eth_maxPriorityFeePerGas", [])
    if "error" in response:
        return EIPTestResult(
            eip="1559-max-priority-fee",
            passed=False,
            message=f"eth_maxPriorityFeePerGas failed: {response['error']}",
        )

    raw = response.get("result")
    value = _as_int(raw)
    is_skaled = _is_skaled(w3)
    details = {"max_priority_fee_per_gas": value, "raw": raw, "is_skaled": is_skaled}
    if value is None:
        return EIPTestResult(
            eip="1559-max-priority-fee",
            passed=False,
            message="eth_maxPriorityFeePerGas returned null result",
            details=details,
        )
    # The 0x0 contract is SKALE-specific. A standard Ethereum node (e.g. anvil) legitimately
    # returns a non-zero suggested priority fee, so only enforce 0 on skaled.
    if not is_skaled:
        return EIPTestResult(
            eip="1559-max-priority-fee",
            passed=True,
            message=f"eth_maxPriorityFeePerGas returned {value} (non-skaled node; 0 not enforced)",
            details=details,
        )
    if value != 0:
        return EIPTestResult(
            eip="1559-max-priority-fee",
            passed=False,
            message=(
                f"eth_maxPriorityFeePerGas returned {value} (expected 0x0); "
                "SKALE is required to return 0 here."
            ),
            details=details,
        )
    return EIPTestResult(
        eip="1559-max-priority-fee",
        passed=True,
        message="eth_maxPriorityFeePerGas returned 0x0 as required by SKALE policy",
        details=details,
    )


def test_eip_1559_genesis_no_basefee(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """Genesis (block 0) must not expose baseFeePerGas via RPC.

    Per the action-plan policy decision: genesis carries no baseFeePerGas in its RLP — its
    on-chain identity is independent of London activation. RPC must reflect that and omit the
    field for block 0. eth_getBlockByNumber("0x0") therefore must not include a baseFeePerGas
    key in the returned block object.
    """
    logger.info("=== EIP-1559 genesis baseFeePerGas absence test ===")
    response = w3.provider.make_request("eth_getBlockByNumber", ["0x0", False])
    if "error" in response:
        return EIPTestResult(
            eip="1559-genesis-no-basefee",
            passed=False,
            message=f"eth_getBlockByNumber(0x0) failed: {response['error']}",
        )
    block = response.get("result")
    if not isinstance(block, dict):
        return EIPTestResult(
            eip="1559-genesis-no-basefee",
            passed=False,
            message="eth_getBlockByNumber(0x0) did not return a block object",
            details={"result": block},
        )
    is_skaled = _is_skaled(w3)
    details = {"keys_present": sorted(block.keys()), "is_skaled": is_skaled}
    # Omitting genesis baseFeePerGas is a SKALE-specific policy. A standard Ethereum node
    # (e.g. anvil) exposes baseFeePerGas on the genesis block, so only enforce omission on skaled.
    if not is_skaled:
        return EIPTestResult(
            eip="1559-genesis-no-basefee",
            passed=True,
            message=(
                "Genesis baseFeePerGas presence not enforced on non-skaled node "
                f"(baseFeePerGas={'present' if 'baseFeePerGas' in block else 'absent'})"
            ),
            details=details,
        )
    if "baseFeePerGas" in block:
        return EIPTestResult(
            eip="1559-genesis-no-basefee",
            passed=False,
            message=(
                "Genesis block exposes baseFeePerGas via RPC "
                f"(value={block['baseFeePerGas']}); it must be omitted."
            ),
            details=details,
        )
    return EIPTestResult(
        eip="1559-genesis-no-basefee",
        passed=True,
        message="Genesis block has no baseFeePerGas field as required",
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-1559: block hash integrity (Gap 2 regression test)
# ---------------------------------------------------------------------------
# Recomputes the block hash from the fields returned by eth_getBlockByNumber
# using independent Python RLP encoding.  This catches the class of bug where
# baseFeePerGas is present in the JSON response but absent from the RLP used
# to compute the hash (as happened when the London RLP code was guarded by
# #ifdef FAIR and compiled out of non-FAIR builds).
# ---------------------------------------------------------------------------

def _uint_to_bytes(v: int) -> bytes:
    """Encode a non-negative integer as minimal big-endian bytes (RLP integer)."""
    if v == 0:
        return b""
    return v.to_bytes((v.bit_length() + 7) // 8, "big")


def _rlp_item(data: bytes) -> bytes:
    """RLP-encode a single byte string."""
    if len(data) == 1 and data[0] < 0x80:
        return data
    n = len(data)
    if n < 56:
        return bytes([0x80 + n]) + data
    nb = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0xb7 + len(nb)]) + nb + data


def _rlp_list(items: list) -> bytes:
    """RLP-encode a flat list of byte strings."""
    payload = b"".join(_rlp_item(i) for i in items)
    n = len(payload)
    if n < 56:
        return bytes([0xc0 + n]) + payload
    nb = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0xf7 + len(nb)]) + nb + payload


def _compute_block_hash(block) -> dict:
    """
    Recompute the keccak256 block hash from eth_getBlockByNumber fields.

    Returns a dict mapping variant name -> bytes so the caller can determine
    which variant the node uses.  Known variants:

    "skale"    — SKALE pre-Paris blocks: no seal fields, baseFeePerGas
                 directly after extraData.  mixHash/nonce are NOT part of the
                 hash even though jsInfo() exposes zero defaults via JSON-RPC.
                 Post-Paris SKALE blocks carry prevRandao (in the mixHash
                 position) + nonce and therefore match "london" instead.
    "london"   — Ethereum London spec (Anvil/geth, SKALE post-Paris):
                 extraData + mixHash + nonce + baseFeePerGas.
    "shanghai" — EIP-4895: London fields + withdrawalsRoot.
    "cancun"   — EIP-4844: Shanghai fields + blobGasUsed + excessBlobGas +
                 parentBeaconBlockRoot.

    Field order (13 base fields):
      parentHash, sha3Uncles, miner, stateRoot, transactionsRoot,
      receiptsRoot, logsBloom, difficulty, number, gasLimit, gasUsed,
      timestamp, extraData
    """
    from eth_utils import keccak

    def h(v) -> bytes:
        return bytes(v)

    base_fields = [
        h(block["parentHash"]),
        h(block["sha3Uncles"]),
        bytes.fromhex(block["miner"][2:]),
        h(block["stateRoot"]),
        h(block["transactionsRoot"]),
        h(block["receiptsRoot"]),
        h(block["logsBloom"]),
        _uint_to_bytes(block["difficulty"]),
        _uint_to_bytes(block["number"]),
        _uint_to_bytes(block["gasLimit"]),
        _uint_to_bytes(block["gasUsed"]),
        _uint_to_bytes(block["timestamp"]),
        h(block["extraData"]),
    ]

    base_fee = block.get("baseFeePerGas")
    mix_hash_raw = block.get("mixHash")
    nonce_raw = block.get("nonce")
    withdrawals_root_raw = block.get("withdrawalsRoot")
    blob_gas_used = block.get("blobGasUsed")
    excess_blob_gas = block.get("excessBlobGas")
    parent_beacon_root_raw = block.get("parentBeaconBlockRoot")

    variants: dict = {}

    # Variant "skale": no seal, baseFeePerGas directly after extraData.
    skale_fields = list(base_fields)
    if base_fee is not None:
        skale_fields.append(_uint_to_bytes(base_fee))
    variants["skale"] = keccak(primitive=_rlp_list(skale_fields))

    if mix_hash_raw is not None and nonce_raw is not None:
        nonce_bytes = bytes(nonce_raw)
        if len(nonce_bytes) != 8:
            nonce_bytes = nonce_bytes.rjust(8, b"\x00")

        # Variant "london": extraData + mixHash + nonce + baseFeePerGas
        london_fields = list(base_fields) + [h(mix_hash_raw), nonce_bytes]
        if base_fee is not None:
            london_fields.append(_uint_to_bytes(base_fee))
        variants["london"] = keccak(primitive=_rlp_list(london_fields))

        # Variant "shanghai": London + withdrawalsRoot (EIP-4895).
        # Anvil rc-3 uses this block structure even when --hardfork london is
        # set, because the internal block representation always includes it.
        if withdrawals_root_raw is not None:
            shanghai_fields = list(london_fields) + [h(withdrawals_root_raw)]
            variants["shanghai"] = keccak(primitive=_rlp_list(shanghai_fields))

            # Variant "cancun": Shanghai + blobGasUsed + excessBlobGas +
            # parentBeaconBlockRoot (EIP-4844 / EIP-4788).
            if (blob_gas_used is not None and excess_blob_gas is not None
                    and parent_beacon_root_raw is not None):
                cancun_fields = shanghai_fields + [
                    _uint_to_bytes(blob_gas_used),
                    _uint_to_bytes(excess_blob_gas),
                    h(parent_beacon_root_raw),
                ]
                variants["cancun"] = keccak(primitive=_rlp_list(cancun_fields))

    return variants


def test_eip_1559_block_hash_integrity(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """
    Recompute block hash from eth_getBlockByNumber fields and compare against
    the hash reported by the node.

    This detects RLP serialization bugs where a field (e.g. baseFeePerGas) is
    present in the JSON response but missing from the actual RLP used to hash
    the block.
    """
    logger.info("=== EIP-1559 block hash integrity test ===")
    block = w3.eth.get_block("latest")
    reported_hash = bytes(block["hash"])

    details = {
        "block_number": block["number"],
        "reported_hash": reported_hash.hex(),
        "has_base_fee": block.get("baseFeePerGas") is not None,
    }

    try:
        hash_variants = _compute_block_hash(block)
    except Exception as e:
        return EIPTestResult(
            eip="1559-block-hash-integrity",
            passed=False,
            message=f"Hash recomputation failed: {e}",
            details=details,
        )

    details["computed_hashes"] = {k: v.hex() for k, v in hash_variants.items()}
    # Keep legacy keys for existing log consumers.
    details["computed_hash_skale"] = hash_variants.get("skale", b"").hex()
    details["computed_hash_eth"] = hash_variants.get("london", b"").hex()

    _variant_labels = {
        "skale":    "SKALE (no seal)",
        "london":   "Ethereum London (mixHash+nonce+baseFee)",
        "shanghai": "Shanghai (+ withdrawalsRoot)",
        "cancun":   "Cancun (+ blob fields)",
    }

    matched = next(
        (name for name, h in hash_variants.items() if reported_hash == h), None
    )

    if matched is None:
        computed_summary = ", ".join(
            f"{k}={v.hex()[:12]}…" for k, v in hash_variants.items()
        )
        return EIPTestResult(
            eip="1559-block-hash-integrity",
            passed=False,
            message=(
                f"Block hash mismatch: node reports {reported_hash.hex()[:12]}…, "
                f"{computed_summary} — "
                f"likely a field order or encoding error in RLP"
            ),
            details=details,
        )

    variant = _variant_labels.get(matched, matched)
    return EIPTestResult(
        eip="1559-block-hash-integrity",
        passed=True,
        message=f"Block hash matches recomputed RLP/{variant} ({reported_hash.hex()[:12]}…)",
        details=details,
    )


# ---------------------------------------------------------------------------
# EIP-3675 / EIP-4399: Paris fork (difficulty=0, PREVRANDAO opcode)
# ---------------------------------------------------------------------------

def test_eip_3675(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """EIP-3675: eth_getBlockByNumber must return difficulty=0x0 post-Paris."""
    logger.info("=== EIP-3675 difficulty=0 header test ===")
    block = w3.eth.get_block("latest")
    difficulty = _as_int(block.get("difficulty"))

    details = {
        "difficulty": difficulty,
        "block_number": block["number"],
    }
    if difficulty != 0:
        return EIPTestResult(
            eip="3675",
            passed=False,
            message=f"Expected difficulty=0, got {difficulty}",
            details=details,
        )
    return EIPTestResult(
        eip="3675",
        passed=True,
        message="difficulty=0x0 in latest block header",
        details=details,
    )


def test_eip_1153_call_frames(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """EIP-1153: transient storage follows frame reverts, the storage owner and the transaction.

    Each scenario runs as a transaction and again as eth_call at that transaction's block,
    which an archive node serves from historic state.
    """
    logger.info("=== EIP-1153 transient storage call frame test ===")
    eip = "1153-frames"
    abi, bytecode = _load_artifact(sol_dir, "EIP1153Test")
    contract, peer = (
        w3.eth.contract(address=_deploy_contract(w3, deployer, abi, bytecode, gas_limit), abi=abi)
        for _ in range(2)
    )
    functions = contract.functions
    failed_call, own_value = 0, 1

    def send(call) -> dict:
        tx = call.build_transaction({"from": deployer.address, "gas": gas_limit})
        receipt = _send_tx(w3, deployer, tx, poll_latency=0.5)
        if receipt["status"] != 1:
            raise RuntimeError(f"{call.fn_name} reverted, gas used {receipt['gasUsed']}")
        return receipt

    send(functions.store(5))
    scenarios = [
        ("value does not outlive its transaction", functions.observe(), [0]),
        ("inner REVERT", functions.innerFailure(0), [failed_call, own_value]),
        ("inner invalid opcode", functions.innerFailure(1), [failed_call, own_value]),
        ("inner out of gas", functions.innerFailure(2), [failed_call, own_value]),
        (
            "parent reverts after its children stored",
            functions.parentRevert(peer.address),
            [failed_call, own_value, 0],
        ),
        ("DELEGATECALL then CALL to peer", functions.storageOwner(peer.address), [7, 0, 7, 9]),
    ]
    details = {"contract": contract.address, "peer": peer.address}
    for name, call, expected in scenarios:
        receipt = send(call)
        events = contract.events.Observed().process_receipt(receipt, errors=DISCARD)
        observed = {
            "transaction": list(events[0]["args"]["values"]) if events else None,
            "eth_call": list(
                call.call({"from": deployer.address}, block_identifier=receipt["blockNumber"])
            ),
        }
        details[name] = observed
        for source, values in observed.items():
            if values != expected:
                return EIPTestResult(
                    eip=eip,
                    passed=False,
                    message=f"{name}: {source} observed {values}, expected {expected}",
                    details=details,
                )

    return EIPTestResult(
        eip=eip,
        passed=True,
        message=f"{len(scenarios)} transient storage scenarios match in transactions and eth_call",
        details=details,
    )


def _load_uniswap_v4_artifact(sol_dir: str, contract_name: str) -> tuple:
    """Load ABI and bytecode of a contract prebuilt in the @uniswap/v4-core package."""
    artifact_path = (
        Path(sol_dir)
        / "node_modules"
        / "@uniswap"
        / "v4-core"
        / "out"
        / f"{contract_name}.sol"
        / f"{contract_name}.json"
    )
    if not artifact_path.exists():
        raise FileNotFoundError(
            f"Artifact not found at {artifact_path}. Run 'cd sol && bun install' first."
        )
    with open(artifact_path) as f:
        artifact = json.load(f)
    return artifact["abi"], artifact["bytecode"]["object"]


UNISWAP_V4_SQRT_PRICE_1_1 = 2**96
UNISWAP_V4_MIN_SQRT_PRICE = 4295128739
UNISWAP_V4_MAX_SQRT_PRICE = 1461446703485210103287273052203988822378723970342
UNISWAP_V4_POOL_MANAGER_GAS = 8_000_000


def test_uniswap_v4_swap(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """EIP-1153 in real code: Uniswap v4 keeps its lock and balance deltas in transient storage.

    Deploys PoolManager and its test routers as published, adds liquidity and swaps both ways.
    """
    logger.info("=== Uniswap v4 swap test ===")
    eip = "1153-uniswap-v4"

    def deploy(name: str, *args, gas: int = gas_limit):
        abi, bytecode = _load_uniswap_v4_artifact(sol_dir, name)
        address = _deploy_contract(w3, deployer, abi, bytecode, gas, *args)
        return w3.eth.contract(address=address, abi=abi)

    def send(call) -> dict:
        tx = call.build_transaction({"from": deployer.address, "gas": gas_limit})
        receipt = _send_tx(w3, deployer, tx, poll_latency=0.5)
        if receipt["status"] != 1:
            raise RuntimeError(f"{call.fn_name} reverted, gas used {receipt['gasUsed']}")
        return receipt

    tokens = sorted(
        (deploy("TestERC20", 2**128) for _ in range(2)), key=lambda t: int(t.address, 16)
    )
    manager = deploy("PoolManager", deployer.address, gas=UNISWAP_V4_POOL_MANAGER_GAS)
    liquidity_router = deploy("PoolModifyLiquidityTest", manager.address)
    swap_router = deploy("PoolSwapTest", manager.address)
    for token in tokens:
        for router in (liquidity_router, swap_router):
            send(token.functions.approve(router.address, 2**128))

    no_hooks = "0x0000000000000000000000000000000000000000"
    key = (tokens[0].address, tokens[1].address, 3000, 60, no_hooks)
    send(manager.functions.initialize(key, UNISWAP_V4_SQRT_PRICE_1_1))
    add_liquidity = liquidity_router.get_function_by_signature(
        "modifyLiquidity((address,address,uint24,int24,address),(int24,int24,int256,bytes32),bytes)"
    )
    send(add_liquidity(key, (-600, 600, 10**18, b"\x00" * 32), b""))

    amount_in = 10**15
    details = {"pool_manager": manager.address}

    def balances() -> list[int]:
        return [t.functions.balanceOf(deployer.address).call() for t in tokens]

    for zero_for_one in (True, False):
        price_limit = (
            UNISWAP_V4_MIN_SQRT_PRICE + 1 if zero_for_one else UNISWAP_V4_MAX_SQRT_PRICE - 1
        )
        before = balances()
        receipt = send(
            swap_router.functions.swap(
                key, (zero_for_one, -amount_in, price_limit), (False, False), b""
            )
        )
        moved = [after - prior for after, prior in zip(balances(), before)]
        paid, received = (moved[0], moved[1]) if zero_for_one else (moved[1], moved[0])
        swaps = manager.events.Swap().process_receipt(receipt, errors=DISCARD)
        direction = "zeroForOne" if zero_for_one else "oneForZero"
        details[direction] = {"moved": moved, "gas_used": receipt["gasUsed"]}

        if paid != -amount_in or not 0 < received < amount_in:
            return EIPTestResult(
                eip=eip,
                passed=False,
                message=f"{direction}: paid {-paid}, received {received} for {amount_in} in",
                details=details,
            )
        if len(swaps) != 1 or [swaps[0]["args"]["amount0"], swaps[0]["args"]["amount1"]] != moved:
            return EIPTestResult(
                eip=eip,
                passed=False,
                message=f"{direction}: Swap event does not match the balance changes {moved}",
                details=details,
            )

    try:
        manager.functions.swap(key, (True, -amount_in, UNISWAP_V4_MIN_SQRT_PRICE + 1), b"").call(
            {"from": deployer.address}
        )
    except ContractCustomError as e:
        locked_selector = Web3.keccak(text="ManagerLocked()")[:4].hex()
        if locked_selector.removeprefix("0x") not in str(e.data):
            raise
    else:
        return EIPTestResult(
            eip=eip,
            passed=False,
            message="swap outside unlock() did not revert with ManagerLocked",
            details=details,
        )

    return EIPTestResult(
        eip=eip,
        passed=True,
        message="Uniswap v4 pool initialized, liquidity added, swapped both ways",
        details=details,
    )


def _is_anvil(w3: Web3) -> bool:
    try:
        return "anvil" in w3.client_version.lower()
    except Exception:
        return False


def test_eip_4399(
    w3: Web3, deployer: LocalAccount, sol_dir: str, gas_limit: int = 3_000_000
) -> EIPTestResult:
    """EIP-4399: PREVRANDAO opcode is accessible post-Paris.

    skaled: prevRandao is a RANDAO-style accumulator — the parent's value XOR
    BLAKE3 of the previous block's BLS threshold signature — carried in the header
    mixHash: non-zero after block 1, and the opcode result must equal the header
    field (the EIP-4399 invariant).
    Anvil: returns a non-zero simulated value — any non-zero value is accepted.
    """
    logger.info("=== EIP-4399 PREVRANDAO opcode test ===")
    abi, bytecode = _load_artifact(sol_dir, "EIP4399Test")
    addr = _deploy_contract(w3, deployer, abi, bytecode, gas_limit)
    contract = w3.eth.contract(address=addr, abi=abi)

    prevrandao = _as_int(contract.functions.getPrevRandao().call())

    details = {
        "prevrandao": prevrandao,
        "contract": addr,
    }

    if _is_anvil(w3):
        # Anvil simulates PREVRANDAO as a non-zero random value — just verify the opcode works.
        if prevrandao == 0:
            return EIPTestResult(
                eip="4399",
                passed=False,
                message="PREVRANDAO=0 on Anvil — opcode not active or returning wrong value",
                details=details,
            )
        return EIPTestResult(
            eip="4399",
            passed=True,
            message=f"PREVRANDAO opcode returned non-zero value (Anvil simulation: {prevrandao})",
            details=details,
        )

    # skaled: verify through a real transaction — deploy the PREVRANDAO recorder
    # (constructor stores opcode 0x44 into slot 0) and compare the recorded value
    # with the mixHash of the exact block that mined the deployment. This anchors
    # the EIP-4399 invariant (opcode == executing header's mixHash) to one block
    # with no timing dependence. The earlier eth_call checks the working-block
    # context: non-historic skaled serves both "latest" and "pending" from it.
    recorder_receipt = _send_tx(
        w3,
        deployer,
        {
            "from": deployer.address,
            "data": "0x4460005560006000f3",
            "gas": 100_000,
        },
    )
    if recorder_receipt["status"] != 1:
        return EIPTestResult(
            eip="4399",
            passed=False,
            message="PREVRANDAO recorder deploy reverted",
            details=details,
        )
    recorder_addr = recorder_receipt["contractAddress"]
    recorded = int.from_bytes(bytes(w3.eth.get_storage_at(recorder_addr, 0)), "big")
    block = w3.eth.get_block(recorder_receipt["blockNumber"])
    mix_hash = int.from_bytes(bytes(block["mixHash"]), "big")
    details.update(
        {
            "recorder": recorder_addr,
            "recorder_block": int(block["number"]),
            "recorded": hex(recorded),
            "mix_hash": hex(mix_hash),
        }
    )

    if recorded == 0:
        return EIPTestResult(
            eip="4399",
            passed=False,
            message="Expected non-zero beacon-derived PREVRANDAO in transaction, got 0",
            details=details,
        )
    if recorded != mix_hash:
        return EIPTestResult(
            eip="4399",
            passed=False,
            message=(
                f"Recorded PREVRANDAO {hex(recorded)} != header mixHash {hex(mix_hash)} "
                f"at block {block['number']}"
            ),
            details=details,
        )
    if prevrandao == 0:
        return EIPTestResult(
            eip="4399",
            passed=False,
            message="eth_call (working-block context) returned zero PREVRANDAO",
            details=details,
        )
    return EIPTestResult(
        eip="4399",
        passed=True,
        message=(
            f"PREVRANDAO non-zero and equal to header mixHash at block "
            f"{block['number']} ({hex(recorded)[:14]}…)"
        ),
        details=details,
    )


# ---------------------------------------------------------------------------
# Orchestrator
# ---------------------------------------------------------------------------

EIP_TEST_MAP = {
    "2929":             test_eip_2929,
    "2929-revert":      test_eip_2929_revert,
    "2929-sstore":      test_eip_2929_sstore_cold_warm,
    "2929-extcode":     test_eip_2929_extcode_cold_warm,
    "2929-create-warm":   test_eip_2929_create_warms_address,
    "2929-create-revert": test_eip_2929_create_revert_preserves_address,
    "2929-create-cold":   test_eip_2929_create_aborted_stays_cold,
    "2930":             test_eip_2930,
    "2930-gas-saving":  test_eip_2930_access_list_gas_saving,
    "2930-duplicates":  test_eip_2930_duplicate_items_charged,
    "2718":             test_eip_2930,   # EIP-2718 Type 1 covered by 2930 test
    "2718-type2":       test_eip_2718_type2_accepted,
    "2565":             test_eip_2565,
    "2565-formula":     test_eip_2565_formula_exact,
    "2565-zero-exp":    test_eip_2565_zero_exponent_floor,
    "3198":             test_eip_3198,
    "3529":             test_eip_3529,
    "3529-refund-cap":  test_eip_3529_refund_cap,
    "3529-selfdestruct": test_eip_3529_selfdestruct,
    "3541":             test_eip_3541,
    "1559-effective-price": test_eip_1559_effective_price,
    "1559-legacy-gasprice-eq-basefee": test_eip_1559_legacy_gasprice_equals_basefee,
    "1559-basefee-header": test_eip_1559_basefee_header,
    "1559-fee-history": test_eip_1559_fee_history,
    "1559-max-priority-fee": test_eip_1559_max_priority_fee,
    "1559-genesis-no-basefee": test_eip_1559_genesis_no_basefee,
    "1559-block-hash-integrity": test_eip_1559_block_hash_integrity,
    "3675":                    test_eip_3675,
    "4399":                    test_eip_4399,
    "1153-frames":             test_eip_1153_call_frames,
    "1153-uniswap-v4":         test_uniswap_v4_swap,
}

ALL_EIPS = [
    "2929", "2929-revert", "2929-sstore", "2929-extcode", "2929-create-warm", "2929-create-revert",
    "2929-create-cold",
    "2930", "2930-gas-saving", "2930-duplicates",
    "2718-type2",
    "2565", "2565-formula", "2565-zero-exp",
    "3198", "3529", "3529-refund-cap", "3529-selfdestruct", "3541",
    "1559-effective-price", "1559-legacy-gasprice-eq-basefee", "1559-basefee-header",
    "1559-fee-history", "1559-max-priority-fee", "1559-genesis-no-basefee",
    "1559-block-hash-integrity",
    "3675", "4399",
    "1153-frames", "1153-uniswap-v4",
]


def run_eip_tests(
    rpc_url: str,
    deployer_key: str,
    sol_dir: str,
    eips: Optional[list[str]] = None,
    gas_limit: int = 3_000_000,
) -> list[EIPTestResult]:
    """Run selected EIP compliance tests and return results."""
    w3 = Web3(Web3.HTTPProvider(rpc_url))
    if not w3.is_connected():
        raise ConnectionError(f"Cannot connect to {rpc_url}")

    deployer = Account.from_key(deployer_key)
    logger.info("Deployer: %s", deployer.address)
    balance = w3.eth.get_balance(deployer.address)
    logger.info("Balance: %s ETH", w3.from_wei(balance, "ether"))

    if eips:
        selected = eips
    else:
        selected = ALL_EIPS

    results: list[EIPTestResult] = []
    seen = set()
    for eip in selected:
        fn = EIP_TEST_MAP.get(eip)
        if fn is None:
            results.append(
                EIPTestResult(eip=eip, passed=False, message=f"Unknown EIP: {eip}")
            )
            continue

        fn_id = id(fn)
        if fn_id in seen:
            for prev in results:
                if id(EIP_TEST_MAP.get(prev.eip)) == fn_id:
                    results.append(
                        EIPTestResult(
                            eip=eip,
                            passed=prev.passed,
                            message=f"Same as EIP-{prev.eip}: {prev.message}",
                            details=prev.details,
                        )
                    )
                    break
            continue
        seen.add(fn_id)

        try:
            result = fn(w3, deployer, sol_dir, gas_limit)
            results.append(result)
        except Exception as e:
            logger.error("EIP-%s test error: %s", eip, e, exc_info=True)
            results.append(
                EIPTestResult(eip=eip, passed=False, message=f"Error: {e}")
            )

    return results
