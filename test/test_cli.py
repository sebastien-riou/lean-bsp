import json
import os

import pytest

from leanbsp.cli import EXIT_ERROR, EXIT_MANUAL, main


def bdir_of(workspace):
    return workspace.app / 'build' / 'fake' / 'only'


def test_build_from_app_directory(workspace, capfd):
    assert main(['build', '--define', 'OVERRIDDEN=cli']) == 0
    bdir = bdir_of(workspace)
    app_json = json.loads((bdir / '.lean-bsp' / 'app.json').read_text())
    assert app_json['sources'] == [str(workspace.app / 'main.c')]
    assert app_json['include_dirs'] == [str(workspace.app / 'inc')]
    assert app_json['defines'] == ['FROM_APP=1', 'OVERRIDDEN=cli']
    assert app_json['lib'] is None
    record = json.loads((bdir / '.lean-bsp' / 'build-result.json').read_text())
    assert record['bsp'] == {'name': 'fake', 'path': str(workspace.bsp), 'version': '1.2.3'}
    assert record['target'] == 'only'
    assert record['defines'] == ['FROM_APP=1', 'OVERRIDDEN=cli']
    assert record['artifact']['elf'] == str(bdir / 'fake.elf')
    out = capfd.readouterr().out
    assert out.splitlines()[-1].startswith('{"status": "ok"')  # stdout ends with the BSP's JSON line


def test_load_and_run_rederive_the_build_directory(workspace, monkeypatch, capfd):
    assert main(['build']) == 0
    assert main(['load']) == 0
    assert (bdir_of(workspace) / 'loaded').read_text() == 'only'
    monkeypatch.setenv('FAKE_EXIT', '5')
    assert main(['run', '--timeout', '-1', '--until', 'done']) == 5  # the application's exit code becomes ours
    assert json.loads((bdir_of(workspace) / 'ran').read_text())[-4:] == ['--timeout', '-1', '--until', 'done']
    assert '"com_device": "/dev/fake0"' in capfd.readouterr().out


def test_bdir_alone_names_a_build(workspace, tmp_path, monkeypatch):
    bdir = tmp_path / 'elsewhere'
    assert main(['build', '--bdir', str(bdir)]) == 0
    monkeypatch.chdir(tmp_path)  # outside any application: --bdir must be enough
    assert main(['load-run', '--bdir', str(bdir), '--detach']) == 0
    assert '--detach' in json.loads((bdir / 'ran').read_text())


def test_load_run_builds_when_needed(workspace):
    assert main(['load-run']) == 0
    assert (bdir_of(workspace) / 'fake.elf').is_file()


def test_run_without_build(workspace, capfd):
    assert main(['run']) == EXIT_ERROR
    assert 'run lbsp build first' in capfd.readouterr().err


def test_manual_status(workspace, monkeypatch, capfd):
    assert main(['build']) == 0
    monkeypatch.setenv('FAKE_STATUS', 'manual')
    assert main(['load']) == EXIT_MANUAL
    assert 'manual step: forced manual' in capfd.readouterr().err


def test_failed_build_removes_previous_result(workspace, monkeypatch):
    assert main(['build']) == 0
    monkeypatch.setenv('FAKE_STATUS', 'error')
    assert main(['build']) == EXIT_ERROR
    assert not (bdir_of(workspace) / '.lean-bsp' / 'build-result.json').exists()


def test_check_rejects_missing_primitive(workspace, capfd):
    toml = workspace.app / 'app.toml'
    toml.write_text(toml.read_text().replace('uart = true', 'uart = true\nbutton = true'))
    assert main(['check']) == EXIT_ERROR
    assert 'lacks primitive(s) required by demo: button' in capfd.readouterr().out
    assert main(['build']) == EXIT_ERROR  # build runs the same check first


def test_check_rejects_modified_header(workspace, capfd):
    header = workspace.bsp / 'include' / 'bsp_api.h'
    header.write_text(header.read_text().replace('void      bsp_reset(void);', 'void      bsp_reset(int);'))
    assert main(['check']) == EXIT_ERROR
    assert 'differs from the canonical bsp_api.h' in capfd.readouterr().out


def test_env_default_bsp_beats_app_toml(workspace, monkeypatch, capfd):
    monkeypatch.setenv('LEAN_BSP_DEFAULT_BSP', 'elsewhere')
    assert main(['check']) == EXIT_ERROR
    assert "BSP 'elsewhere' is not cloned" in capfd.readouterr().err
    assert main(['check', '--bsp', 'fake']) == 0  # --bsp beats the environment


def test_unknown_bsp_lists_local_ones(workspace, capfd):
    assert main(['check', '--bsp', 'nowhere']) == EXIT_ERROR
    assert 'BSPs available in' in capfd.readouterr().err


def test_bsp_given_as_path(workspace, tmp_path, capfd):
    assert main(['check', '--bsp', str(workspace.bsp)]) == 0


@pytest.mark.parametrize(
    ('argv', 'expected'),
    [
        (['load-run', '--app', '../lean-app-typo'], '--app ../lean-app-typo: {ws}/lean-app-typo does not exist'),
        (['load-run', '--app', 'main.c'], '--app main.c: {ws}/lean-app-demo/main.c is not a directory'),
        (['check', '--bsp', '../lean-bsp-typo'], '--bsp ../lean-bsp-typo: {ws}/lean-bsp-typo does not exist'),
        (['run', '--bdir', 'build/typo'], '--bdir build/typo: {ws}/lean-app-demo/build/typo does not exist'),
        (['run', '--bsp', 'fake'], '{ws}/lean-app-demo/build/fake/only does not exist; run lbsp build first'),
    ],
)
def test_missing_paths_are_named_as_such(workspace, capfd, argv, expected):
    assert main(argv) == EXIT_ERROR
    assert expected.format(ws=workspace.root) in capfd.readouterr().err


def test_existing_dir_without_app_toml(workspace, capfd):
    assert main(['build', '--app', str(workspace.bsp)]) == EXIT_ERROR
    assert 'is not an application: it has no app.toml' in capfd.readouterr().err


def test_no_app_toml(workspace, tmp_path, monkeypatch, capfd):
    monkeypatch.chdir(tmp_path)
    assert main(['build']) == EXIT_ERROR
    assert 'no app.toml' in capfd.readouterr().err


def test_multi_target_needs_target(workspace, capfd):
    toml = workspace.bsp / 'bsp.toml'
    toml.write_text(toml.read_text() + '\n[[bsp.targets]]\nname = "second"\ncpu = "c"\ntoolchain = "t"\nrun_mode = "manual"\n')
    assert main(['build']) == EXIT_ERROR
    assert 'pick one with --target: only, second' in capfd.readouterr().err
    assert main(['build', '--target', 'second']) == 0
    assert (workspace.app / 'build' / 'fake' / 'second' / 'fake.elf').is_file()


def test_list_and_show(workspace, capfd):
    assert main(['list-bsps', '--json']) == 0
    rows = {r['name']: r for r in json.loads(capfd.readouterr().out)}
    assert rows['fake']['cloned'] == str(workspace.bsp)
    assert rows['elsewhere']['cloned'] is None
    assert main(['show-bsp', 'fake']) == 0
    assert 'target:      only (cpu fake-cpu' in capfd.readouterr().out


def test_capabilities_merges_static_and_dynamic(workspace, capfd):
    assert main(['capabilities', '--json']) == 0
    caps = json.loads(capfd.readouterr().out)
    assert caps['name'] == 'fake'
    assert caps['targets'][0]['cflags'] == ['-mfake']
    assert caps['dynamic'] == {'fake': True}


def test_cores_and_each_target_s_core_are_shown(workspace, capfd):
    toml = workspace.bsp / 'bsp.toml'
    text = toml.read_text().replace('[[bsp.targets]]', '[[bsp.cores]]\nid = "big"\ncpu = "fake-cpu"\ncount = 2\n'
                                    'description = "the application cores"\n\n[[bsp.targets]]\ncore_id = "big"', 1)
    toml.write_text(text)
    assert main(['capabilities']) == 0
    out = capfd.readouterr().out
    assert 'core big x2 (fake-cpu): the application cores' in out and 'target only: on core big, cpu fake-cpu' in out
    assert main(['capabilities', '--json']) == 0
    caps = json.loads(capfd.readouterr().out)
    assert caps['cores'] == [{'id': 'big', 'cpu': 'fake-cpu', 'cflags': None, 'count': 2,
                              'description': 'the application cores'}]
    assert caps['targets'][0]['core_id'] == 'big'
    assert main(['show-bsp', 'fake']) == 0
    out = capfd.readouterr().out
    assert 'core:        big x2 (fake-cpu)' in out and '(on core big, cpu fake-cpu' in out


def make_bsp_1_2_with_a_region(workspace):
    from leanbsp.compat import canonical_header
    toml = workspace.bsp / 'bsp.toml'
    text = toml.read_text().replace('lean_bsp_contract_version = "1.0"', 'lean_bsp_contract_version = "1.2"')
    text = text.replace('[[bsp.targets]]', '[[bsp.nvm_regions]]\nname = "data"\nbase = 0x10000\nsize = 0x4000\n'
                        'page_size = 2048\nwrite_size = 8\n\n[[bsp.targets]]', 1)
    toml.write_text(text)
    (workspace.bsp / 'include' / 'bsp_api.h').write_bytes(canonical_header('1.2'))


def test_nvm_regions_are_shown_and_reach_the_build(workspace, capfd):
    make_bsp_1_2_with_a_region(workspace)
    assert main(['show-bsp', 'fake']) == 0
    assert 'nvm region:  data at 0x00010000, 16 KiB, pages of 2048 bytes, writes of 8' in capfd.readouterr().out
    assert main(['capabilities', '--json']) == 0
    assert json.loads(capfd.readouterr().out)['nvm_regions'] == [
        {'name': 'data', 'base': 0x10000, 'size': 0x4000, 'page_size': 2048, 'write_size': 8, 'zero_overwrite': False}]
    assert main(['build']) == 0
    app_json = json.loads((bdir_of(workspace) / '.lean-bsp' / 'app.json').read_text())
    assert app_json['defines'] == [
        'LEAN_BSP_NVM_REGIONS=1', 'LEAN_BSP_NVM0_BASE=0x00010000', 'LEAN_BSP_NVM0_SIZE=0x4000',
        'LEAN_BSP_NVM0_PAGE_SIZE=2048', 'LEAN_BSP_NVM0_WRITE_SIZE=8', 'LEAN_BSP_NVM0_ZERO_OVERWRITE=0',
        'FROM_APP=1', 'OVERRIDDEN=app',
    ]


def make_bsp_1_5(workspace):
    from leanbsp.compat import contract_file
    toml = workspace.bsp / 'bsp.toml'
    text = toml.read_text().replace('lean_bsp_contract_version = "1.0"', 'lean_bsp_contract_version = "1.5"')
    text = text.replace('[[bsp.targets]]', '[bsp.mcu]\nvendor = "Acme"\npart = "AC123-Q"\nfamilies = ["AC1"]\n'
                        'reserved = ["TIMER0"]\n\n[[bsp.parts]]\nrole = "flash"\nvendor = "Winbond"\n'
                        'part = "W25Q32RV"\nchecked = true\n\n[[bsp.targets]]', 1)
    text = text.replace('run_mode = "auto-after-load"', 'run_mode = "auto-after-load"\ntrustzone = "secure"')
    toml.write_text(text)
    (workspace.bsp / 'include' / 'bsp_api.h').write_bytes(contract_file('1.5', 'bsp_api.h'))
    (workspace.bsp / 'src').mkdir()
    (workspace.bsp / 'src' / 'bsp_heap.c').write_bytes(contract_file('1.5', 'bsp_heap.c'))


def test_parts_are_shown_and_reach_the_build(workspace, capfd):
    make_bsp_1_5(workspace)
    assert main(['show-bsp', 'fake']) == 0
    out = capfd.readouterr().out
    assert 'mcu:         Acme AC123-Q (AC1), not checked at startup' in out
    assert 'reserved:    TIMER0' in out and 'part:        flash: Winbond W25Q32RV, checked at startup' in out
    assert '(cpu fake-cpu, none, auto-after-load, TrustZone secure)' in out
    assert main(['capabilities', '--json']) == 0
    caps = json.loads(capfd.readouterr().out)
    assert caps['mcu'] == {'vendor': 'Acme', 'part': 'AC123-Q', 'families': ['AC1'], 'checked': False,
                           'reserved': ['TIMER0']}
    assert caps['parts'] == [{'role': 'flash', 'vendor': 'Winbond', 'part': 'W25Q32RV', 'families': [],
                              'checked': True}]
    target = caps['targets'][0]
    assert target['trustzone'] == 'secure'
    assert target['cc'] is None and 'no none-gcc' in target['toolchain_problem']  # the fake BSP has no toolchain
    assert main(['build']) == 0
    app_json = json.loads((bdir_of(workspace) / '.lean-bsp' / 'app.json').read_text())
    assert app_json['defines'] == [
        'LEAN_BSP_MCU_VENDOR="Acme"', 'LEAN_BSP_MCU_PART="AC123-Q"', 'LEAN_BSP_MCU_IS_AC123_Q=1',
        'LEAN_BSP_MCU_IS_AC1=1',
        'LEAN_BSP_PART_FLASH="W25Q32RV"', 'LEAN_BSP_PART_FLASH_VENDOR="Winbond"', 'LEAN_BSP_PART_FLASH_IS_W25Q32RV=1',
        'LEAN_BSP_TRUSTZONE_SECURE=1', 'FROM_APP=1', 'OVERRIDDEN=app',
    ]



def make_bsp_1_6_with_a_helper(workspace):
    from leanbsp.compat import contract_file
    make_bsp_1_5(workspace)
    toml = workspace.bsp / 'bsp.toml'
    text = toml.read_text().replace('lean_bsp_contract_version = "1.5"', 'lean_bsp_contract_version = "1.6"')
    text = text.replace('cpu_cycle_counter = true', 'cpu_cycle_counter = true\nhelper_cores = true')
    toml.write_text(text.replace('trustzone = "secure"', 'trustzone = "secure"\nhelpers = 1'))
    (workspace.bsp / 'include' / 'bsp_api.h').write_bytes(contract_file('1.6', 'bsp_api.h'))
    (workspace.bsp / 'src' / 'bsp_heap.c').write_bytes(contract_file('1.6', 'bsp_heap.c'))


def test_helpers_are_shown_and_reach_the_build(workspace, capfd):
    assert main(['capabilities', '--json']) == 0
    assert json.loads(capfd.readouterr().out)['targets'][0]['helpers'] == 0  # a BSP without helpers
    make_bsp_1_6_with_a_helper(workspace)
    assert main(['show-bsp', 'fake']) == 0
    assert '(cpu fake-cpu, none, auto-after-load, TrustZone secure, 1 helper): ' in capfd.readouterr().out
    assert main(['capabilities']) == 0
    assert 'TrustZone secure, 1 helper; primitives: ' in capfd.readouterr().out
    assert main(['capabilities', '--json']) == 0
    target = json.loads(capfd.readouterr().out)['targets'][0]
    assert target['helpers'] == 1 and target['primitives']['helper_cores'] is True
    toml = workspace.app / 'app.toml'
    toml.write_text(toml.read_text().replace('uart = true', 'uart = true\nhelper_cores = true'))
    assert main(['build']) == 0
    app_json = json.loads((bdir_of(workspace) / '.lean-bsp' / 'app.json').read_text())
    assert 'LEAN_BSP_HELPERS=1' in app_json['defines']
    assert app_json['defines'].index('LEAN_BSP_HELPERS=1') < app_json['defines'].index('FROM_APP=1')


def test_check_rejects_an_app_needing_helpers_on_a_bsp_without(workspace, capfd):
    toml = workspace.app / 'app.toml'
    toml.write_text(toml.read_text().replace('uart = true', 'uart = true\nhelper_cores = true'))
    assert main(['check']) == EXIT_ERROR
    assert 'lacks primitive(s) required by demo: helper_cores' in capfd.readouterr().out

def test_capabilities_gives_the_compiler(workspace, capfd, tmp_path, monkeypatch):
    bindir = tmp_path / 'tools'
    bindir.mkdir()
    for tool in ('none-gcc', 'none-gcc-ar'):
        (bindir / tool).write_text('#!/bin/sh\n')
        (bindir / tool).chmod(0o755)
    monkeypatch.setenv('PATH', f'{bindir}:{os.environ["PATH"]}')
    monkeypatch.delenv('CROSS_COMPILE', raising=False)
    assert main(['capabilities', '--json']) == 0
    target = json.loads(capfd.readouterr().out)['targets'][0]
    assert (target['cc'], target['ar'], target['toolchain_problem']) == (
        str(bindir / 'none-gcc'), str(bindir / 'none-gcc-ar'), None)
    monkeypatch.setenv('CROSS_COMPILE', f'{bindir}/other-')
    assert main(['capabilities', '--json']) == 0
    target = json.loads(capfd.readouterr().out)['targets'][0]
    assert target['cc'] is None and 'needs a none toolchain' in target['toolchain_problem']


def test_an_application_s_archive_reaches_the_build(workspace, capfd):
    toml = workspace.app / 'app.toml'
    toml.write_text(toml.read_text() + '\n[app.build]\nlib = "out/{cpu}/libdemo.a"\nlink_flags = ["-flto"]\n'
                    '[app.build.link_flags_by_cpu]\nfake-cpu = ["-Wl,--no-relax-gp"]\n')
    assert main(['build']) == 1
    assert 'out/fake-cpu/libdemo.a, which does not exist: build it first' in capfd.readouterr().err
    lib = workspace.app / 'out' / 'fake-cpu' / 'libdemo.a'
    lib.parent.mkdir(parents=True)
    lib.write_bytes(b'!<arch>\n')
    assert main(['build']) == 0
    app_json = json.loads((bdir_of(workspace) / '.lean-bsp' / 'app.json').read_text())
    assert app_json['lib'] == str(lib) and app_json['link_flags'] == ['-flto', '-Wl,--no-relax-gp']


def make_bsp_1_7(workspace):
    """From make_bsp_1_5's BSP."""
    from leanbsp.compat import contract_file
    toml = workspace.bsp / 'bsp.toml'
    toml.write_text(toml.read_text().replace('lean_bsp_contract_version = "1.5"', 'lean_bsp_contract_version = "1.7"'))
    (workspace.bsp / 'include' / 'bsp_api.h').write_bytes(contract_file('1.7', 'bsp_api.h'))


def test_an_application_s_compiler_flags_reach_the_build(workspace, capfd):
    toml = workspace.app / 'app.toml'
    text = toml.read_text().replace('lean_bsp_contract_version = "1.0"', 'lean_bsp_contract_version = "1.7"')
    toml.write_text(text + 'cflags = ["-O2"]\n[app.sources.cflags_by_cpu]\nfake-cpu = ["-flto"]\nother-cpu = ["-x"]\n')
    make_bsp_1_5(workspace)
    assert main(['build']) == 1  # a 1.5 BSP would ignore them
    assert 'demo targets contract 1.7 but BSP fake implements 1.5' in capfd.readouterr().err
    make_bsp_1_7(workspace)
    assert main(['build']) == 0
    app_json = json.loads((bdir_of(workspace) / '.lean-bsp' / 'app.json').read_text())
    assert app_json['cflags'] == ['-O2', '-flto']


def make_bsp_1_8_with_a_cycle_count64(workspace):
    from leanbsp.compat import contract_file
    make_bsp_1_5(workspace)
    bsp_toml = workspace.bsp / 'bsp.toml'
    text = bsp_toml.read_text().replace('lean_bsp_contract_version = "1.5"', 'lean_bsp_contract_version = "1.8"')
    text = text.replace('cpu_cycle_counter = true', 'cpu_cycle_counter = true\ncpu_cycle_counter64 = true')
    bsp_toml.write_text(text)
    (workspace.bsp / 'include' / 'bsp_api.h').write_bytes(contract_file('1.8', 'bsp_api.h'))
    (workspace.bsp / 'src' / 'bsp_heap.c').write_bytes(contract_file('1.8', 'bsp_heap.c'))


def test_the_64_bit_cycle_count_reaches_the_build(workspace, capfd):
    toml = workspace.app / 'app.toml'
    toml.write_text(toml.read_text().replace('uart = true', 'uart = true\ncpu_cycle_counter64 = true'))
    assert main(['check']) == EXIT_ERROR
    assert 'lacks primitive(s) required by demo: cpu_cycle_counter64' in capfd.readouterr().out
    make_bsp_1_8_with_a_cycle_count64(workspace)
    assert main(['capabilities', '--json']) == 0
    assert json.loads(capfd.readouterr().out)['targets'][0]['primitives']['cpu_cycle_counter64'] is True
    assert main(['build']) == 0
    app_json = json.loads((bdir_of(workspace) / '.lean-bsp' / 'app.json').read_text())
    assert app_json['defines'].index('LEAN_BSP_CYCLE_COUNT64=1') < app_json['defines'].index('FROM_APP=1')


def test_doctor(workspace, capfd):
    assert main(['doctor']) == 0
    assert 'fake: ok' in capfd.readouterr().out


@pytest.mark.parametrize('argv', [['fetch', 'nope'], ['show-bsp', 'nope']])
def test_unknown_names(workspace, argv, capfd):
    assert main(argv) == EXIT_ERROR
    assert "unknown BSP 'nope'" in capfd.readouterr().err
