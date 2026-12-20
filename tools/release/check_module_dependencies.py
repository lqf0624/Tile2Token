#!/usr/bin/env python3
"""Check direct C++ include boundaries, including optional and inactive branches."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]

# Each modeled subsystem may use a subset of Core's shared contracts. Do not
# grant general access to Core: it also contains the top-level orchestrators.
CORE_HEADERS = {
    'S0_Workload': ('DenseExecutionProfile DenseModelExecution JsonValue PlatformContracts '
                    'RuntimeReplay SimulationTypes TextSupport'),
    'S1_Runtime': 'PlatformContracts RuntimeReplay TextSupport',
    'S2_Execution': 'PlatformContracts',
    'S3_Memory': 'ResourceSemanticOperationContracts ResourceSemanticTypes TextSupport',
    'S4_Device': ('CalibrationProfiles GpuParticipationContracts KernelEfficiency PlatformContracts '
                  'ResourceSemanticOperationContracts ResourceSemanticTypes RuntimeCapabilities TextSupport'),
    'S5_Collective': 'ResourceSemanticOperationContracts ResourceSemanticTypes',
    'S6_Fabric': ('AdaptiveSharedLink CalibrationProfileJson CycleRefinementContracts ExternalBackendContracts '
                  'JsonValue ResourceSemanticOperationContracts Sha256 TextSupport TimeIntervals'),
    'S8_Validation': 'GpuParticipationContracts JsonValue LayerAdapters PlatformContracts Sha256 TextSupport WindTunnel',
    'S9_Metrics': 'PlatformContracts SimulationTypes TextSupport',
}
IMPORTS = {module: {f'Core/{name}.h' for name in names.split()}
           for module, names in CORE_HEADERS.items()}
IMPORTS['S1_Runtime'].add('S3_Memory/KVMemory.h')
IMPORTS['S2_Execution'].add('S1_Runtime/RuntimeStateMachine.h')
IMPORTS['S6_Fabric'].add('S5_Collective/CollectiveStateMachine.h')
IMPORTS['S8_Validation'].add('S1_Runtime/EngineSemanticProfile.h')

# Explicit exceptions do not grant an edge to the rest of a module.
EXCEPTIONS = {
    # Compatibility aliases expose Fabric types. The state machine must not
    # depend on Fabric, which already imports the collective state machine.
    'include/S5_Collective/CollectiveSemantics.h': {'S6_Fabric/ModularFabric.h'},
    'src/Core/CalibrationProfiles.cpp': {'S8_Validation/CalibrationEvidence.h'},
}
# These are generated, or on a private include path only for a developer target.
PRIVATE = {
    'src/apps/TileSimCLI.cpp': {'S6_Fabric/LegacyS6CliSupport.h'},
    'src/S6_Fabric/VerilatorCreditLinkBackend.cpp': {
        'Vtilesim_credit_link.h', 'verilated.h', 'verilated_vcd_c.h'},
}
SYSTEM = set("""
algorithm any array atomic bitset cctype cerrno charconv chrono cmath csignal cstddef cstdint
cstdio cstdlib cstring deque exception filesystem fstream functional future initializer_list
iomanip iostream iterator limits list locale map memory numeric optional queue random regex set
sstream stdexcept string string_view system_error thread tuple type_traits unordered_map
unordered_set utility variant vector
fcntl.h poll.h signal.h spawn.h sys/socket.h sys/wait.h unistd.h
""".split())


def permitted(source, name):
    tree, module = source.split('/')[:2]
    target = name.split('/')[0]
    if target == module or name in EXCEPTIONS.get(source, ()):
        return True
    if module == 'TileSim':
        return tree == 'include' and target in {'Core', *IMPORTS}
    if module == 'apps':
        return target in {'Core', 'TileSim', 'S6_Fabric', 'S8_Validation', 'S9_Metrics'}
    if module == 'Core':
        return target in set(IMPORTS) - {'S8_Validation', 'S9_Metrics'} or (
            tree == 'src' and name == 'S9_Metrics/EvidenceContracts.h')
    return name in IMPORTS[module]


def allowed(root, source, name, quoted):
    # Require canonical spellings. Reject traversal even when a path resolves
    # back into the project, and never follow private headers into other modules.
    if not re.fullmatch(r'[\w.-]+(?:/[\w.-]+)*', name) or set(name.split('/')) & {'.', '..'}:
        return False
    local = (root / source).parent / name
    public = root / 'include' / name
    if quoted and local.exists():
        return '/' not in name and name.endswith('.h') and local.is_file() and not local.is_symlink()
    if public.exists():
        return (name.endswith('.h') and public.is_file() and public.resolve() == public
                and permitted(source, name))
    if not quoted:
        return name in SYSTEM
    if name == 'DenseArchiveBuildVersion.h':
        return source.startswith('src/Core/') and source.endswith('.cpp')
    return name in PRIVATE.get(source, ())


def check(root):
    root = root.resolve()
    errors = []
    for tree in ('include', 'src'):
        if not (root / tree).is_dir() or (root / tree).is_symlink():
            errors.append(f'{tree}: expected a production directory')
            continue
        for path in sorted((root / tree).rglob('*')):
            source = path.relative_to(root).as_posix()
            if path.is_symlink():
                errors.append(f'{source}: symbolic link in a production tree')
                continue
            if not path.is_file():
                continue
            modules = {'Core', 'TileSim' if tree == 'include' else 'apps', *IMPORTS}
            if (path.suffix not in {'.cpp', '.h'} or len(path.relative_to(root).parts) < 3
                    or source.split('/')[1] not in modules):
                errors.append(f'{source}: undeclared source or module')
                continue
            code = path.read_text(encoding='utf-8').replace('\\\n', '')
            code = re.sub(r'/\*.*?\*/', lambda m: ' ' + '\n' * m[0].count('\n'), code, flags=re.S)
            for line, text in enumerate(code.splitlines(), 1):
                directive = re.match(r'\s*#\s*(include(?:_next)?|import)\b(.*)', text)
                if not directive:
                    continue
                arg = re.match(r'\s*(?:"([^"]+)"|<([^>]+)>)', directive[2])
                if not (directive[1] == 'include' and arg and
                        allowed(root, source, arg[1] or arg[2], bool(arg[1]))):
                    errors.append(f'{source}:{line}: undeclared include: {text.strip()}')
    return errors


if __name__ == '__main__':
    failures = check(ROOT)
    if failures:
        sys.exit('\n'.join(failures))
    print('Production C++ include boundaries passed.')
