"""The audit must not turn embedded data or instruction operands into sites."""
import pytest

from . import config
from .audit_privileged import retained_sites
from .translator import FunctionTranslator

BASE = 0x10000


@pytest.fixture(autouse=True)
def isolate_section_config(monkeypatch):
    # The existing config tests assert the process starts unconfigured.
    # _install replaces these values, so restore them after each audit case.
    for name, value in vars(config).copy().items():
        if name.isupper() or name == '_configured_from':
            monkeypatch.setattr(config, name, value)


def audit_bytes(image, starts=(BASE,)):
    config._install([config.Section('.text', BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin='privileged-audit-test')
    functions = {start: {'start': hex(start), '_addr': start,
                        'end': BASE + len(image), 'size': BASE + len(image) - start,
                        'section': '.text'} for start in starts}
    return retained_sites(FunctionTranslator(image, functions), functions)


def test_dead_bytes_after_jump_are_not_sites():
    assert audit_bytes(bytes.fromhex('eb03fafbc3c3')) == []


def test_opcode_bytes_inside_immediate_are_not_sites():
    assert audit_bytes(bytes.fromhex('b8fafbea9dc3')) == []


def test_reached_sites_survive_and_alias_owners_are_reported():
    sites = audit_bytes(bytes.fromhex('fafbc3'), starts=(BASE, BASE+1))
    assert [(s['address'], s['mnemonic']) for s in sites] == [
        ('0x00010000', 'cli'), ('0x00010001', 'sti')]
    assert len(sites[1]['owners']) == 2


def test_descriptor_instructions_are_candidates_without_runtime_claims():
    image = bytes.fromhex('0f01442406ea0c0001000800c3')
    sites = audit_bytes(image)
    assert [s['mnemonic'] for s in sites] == ['sgdt', 'ljmp']


def test_flag_restore_is_a_candidate_even_without_cli():
    sites = audit_bytes(bytes.fromhex('9c589dc3'))
    assert [s['mnemonic'] for s in sites] == ['popfd']
