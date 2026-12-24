"""
pq test suite -- entry point for run.py.

Post-quantum features of skaled, used from Solidity contracts in mined transactions
on a single skaled node.  Covers the ML-DSA signature verification precompiles
(docs/features/mldsa-precompiles.md), alone and behind a smart account whose calls are
signed with OpenSSL during the run (signer/).

run.py launches the node and calls ``deploy()`` and ``run_tests()``; the tests
themselves are pytest tests in this directory.
"""

import logging
import shlex
import subprocess
from pathlib import Path

import pytest
from eth_account import Account

from result import TestResult

logger = logging.getLogger("pq.suite")

SUITE_DIR = Path(__file__).resolve().parent


def deploy(cfg: dict, env) -> None:
    """Compile the contracts and build the signer; each test deploys what it needs."""
    command = cfg.get("deploy", {}).get("command", "bun hardhat compile")
    logger.info("Compiling contracts: %s", command)
    subprocess.run(shlex.split(command), cwd=SUITE_DIR / "sol", check=True)

    build = cfg["signer"]["build"]
    logger.info("Building the ML-DSA signer: %s", build)
    subprocess.run(shlex.split(build), cwd=SUITE_DIR, check=True)


class _Session:
    """Pytest plugin: hands the node under test to the tests and collects their results."""

    def __init__(self, w3, deployer, signer_command: list[str]):
        self._w3 = w3
        self._deployer = deployer
        self._signer_command = signer_command
        self.results: list[TestResult] = []

    @pytest.fixture(scope="session")
    def w3(self):
        return self._w3

    @pytest.fixture(scope="session")
    def deployer(self):
        return self._deployer

    @pytest.fixture(scope="session")
    def signer_command(self):
        return self._signer_command

    def pytest_runtest_logreport(self, report) -> None:
        if report.when != "call" and not report.failed:
            return
        name = report.nodeid.split("::")[-1]
        message = "passed" if report.passed else str(report.longrepr)[:500]
        self.results.append(TestResult(name=name, passed=report.passed, message=message))


def run_tests(cfg: dict, env) -> dict[str, list[TestResult]]:
    """Run the pytest tests against each node and return results for run.py."""
    deployer = Account.from_key(cfg["type"]["private_key"])
    signer_command = shlex.split(cfg["signer"]["command"])
    all_results = {}
    for label, w3 in env.web3s.items():
        session = _Session(w3, deployer, signer_command)
        exit_code = pytest.main(
            [str(SUITE_DIR), "-v", "--tb=short", "-p", "no:cacheprovider"], plugins=[session]
        )
        if exit_code != pytest.ExitCode.OK and all(r.passed for r in session.results):
            session.results.append(
                TestResult(name="pytest", passed=False, message=f"pytest ended with {exit_code!r}")
            )
        all_results[label] = session.results
    return all_results
