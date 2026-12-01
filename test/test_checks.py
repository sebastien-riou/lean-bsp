"""The board checks under checks/ stay valid for this lean-bsp: their manifests load and name a contract it ships,
and each check is refused by a BSP without what it checks and accepted by one with it."""

from pathlib import Path

import pytest

from leanbsp.compat import problems, supported_contracts
from leanbsp.manifest import load_app, load_bsp
from test_cli import make_bsp_1_6_with_a_helper, make_bsp_1_8_with_a_cycle_count64

CHECKS = Path(__file__).resolve().parents[1] / 'checks'
APPS = sorted(p.parent for p in CHECKS.glob('*/app.toml'))


def test_the_checks_are_found():
    assert {CHECKS / 'helper-check', CHECKS / 'cycle64-check'} <= set(APPS)


@pytest.mark.parametrize('root', APPS, ids=lambda p: p.name)
def test_manifest_loads_against_a_shipped_contract(root):
    app = load_app(root)
    assert app.name == root.name
    assert app.contract_version in supported_contracts()


def test_helper_check_needs_a_bsp_with_helpers(workspace):
    app = load_app(CHECKS / 'helper-check')
    bsp = load_bsp(workspace.bsp)  # contract 1.0, no helpers
    assert problems(app, bsp, bsp.targets[0])
    make_bsp_1_6_with_a_helper(workspace)
    bsp = load_bsp(workspace.bsp)
    assert problems(app, bsp, bsp.targets[0]) == []


def test_cycle64_check_needs_a_bsp_with_the_64_bit_count(workspace):
    app = load_app(CHECKS / 'cycle64-check')
    bsp = load_bsp(workspace.bsp)  # contract 1.0, no 64-bit count
    assert problems(app, bsp, bsp.targets[0])
    make_bsp_1_8_with_a_cycle_count64(workspace)
    toml = workspace.bsp / 'bsp.toml'
    text = toml.read_text().replace('cpu_cycle_counter = true', 'cpu_cycle_counter = true\ncpu_frequency = true')
    toml.write_text(text)  # the check times its span with bsp_cpu_freq_hz
    bsp = load_bsp(workspace.bsp)
    assert problems(app, bsp, bsp.targets[0]) == []
