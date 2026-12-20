"""Package local workloads and snapshot sealed v2 inputs for the native runner."""
from hashlib import sha256
from pathlib import Path
import shutil

from .exporter import MAX_BYTES, ROLES, decode, digest, encode, read_file, require

PACKAGE_SCHEMA = 'tilesim.trace_package.v1alpha1'
WORKLOAD_PRODUCER = 'tilesim-workload-intake'
DATASET_PRODUCER = 'v2-dataset-tilesim-adapter'
WORKLOAD_PROJECTION = 'tilesim.workload_input_projection.v1'
DATASET_PROJECTION = 'trace.tilesim_adapter.v1'
DATASET_PROJECTION_V3 = 'trace.tilesim_dataset_adapter.v3'
SEALED_PROJECTIONS = {
    WORKLOAD_PRODUCER: {'1': {WORKLOAD_PROJECTION}},
    DATASET_PRODUCER: {'2': {DATASET_PROJECTION},
                       '3': {DATASET_PROJECTION, DATASET_PROJECTION_V3}},
}
MAX_MANIFEST_BYTES = 1024**2


def _reference(path, content):
    return {'path': path, 'sha256': digest(content)}


def pack_workload(entry_path, source_path, output):
    """Wrap a resolved workload without changing its requests or scheduling."""
    initial_entry = entry_path.read_bytes()
    entry = decode(initial_entry)
    source_hash = digest(source_path.read_bytes())
    execution_hash = digest(initial_entry)
    package_id = 'workload-' + execution_hash
    identity = {'experiment_id': 'workload-' + source_hash, 'physical_run_id': package_id}
    original_provenance = entry.get('trace_provenance', {})
    require(isinstance(original_provenance, dict), 'workload provenance must be an object')
    defaults = {
        'source_mode': 'synthetic_trace',
        'calibration_level': 'uncalibrated',
        'allowed_claim_scope': 'exploratory',
        'source_id': package_id,
        'generation_path': 'workload_input',
        'capture_or_generation_time': 'not_recorded',
        'upstream_tooling': 'TileSim workload intake',
        'trace_kind': 's0_workload',
        'notes': ['Workload input sealed by TileSim.'],
    }
    # Preserve legacy source annotations separately from the executable package metadata.
    # The development-mode loader previously supplied the missing standard fields.
    provenance = {key: original_provenance.get(key) or value for key, value in defaults.items()}
    legacy_synthetic_scope = (provenance['source_mode'] == 'synthetic_trace' and
                              provenance['allowed_claim_scope'] == 'synthetic_consistency')
    if legacy_synthetic_scope:
        provenance['allowed_claim_scope'] = 'exploratory'
    require(provenance['trace_kind'] == 's0_workload', 'workload provenance must use s0_workload')
    entry['trace_provenance'] = provenance
    requests = entry.get('requests')
    require(isinstance(requests, list) and requests, 'workload requests are required')
    for request in requests:
        require(isinstance(request, dict), 'workload request must be an object')
        for key in ('arrival_time_ps', 'prompt_tokens', 'decode_tokens', 'priority_class'):
            request.setdefault(key, 0)

    evidence = {key: provenance[key] for key in
                ('source_mode', 'source_id', 'calibration_level', 'allowed_claim_scope')}
    evidence.update(generation_method=WORKLOAD_PROJECTION, observed_fields=[])
    request_fields = ('request_id', 'model_id', 'arrival_time_ps', 'prompt_tokens',
                      'decode_tokens', 'priority_class', 'business_group_id')
    replay = entry.get('runtime_replay')
    payloads = {'entry_trace.json': encode(entry)}
    if legacy_synthetic_scope or original_provenance.keys() - defaults.keys():
        payloads['source/entry_provenance.json'] = encode(original_provenance)
    for role in ROLES:
        payload = dict(schema_version=WORKLOAD_PROJECTION, semantic_role=role, **identity,
                       status='generated_during_execution')
        if role == 'request':
            payload = dict(schema_version='tilesim.trace.request.v1',
                           evidence=dict(evidence, inferred_fields=list(request_fields[:-1])),
                           records=[{k: r[k] for k in request_fields if k in r} for r in requests])
        elif role in ('batch', 'iteration') and replay:
            payload.update(status='from_entry_runtime_replay', entry_field='runtime_replay')
        payloads[f'semantic/{role}.json'] = encode(payload)
    files = [_reference(path, content) for path, content in sorted(payloads.items())]
    payloads['upstream_manifest.json'] = encode(dict(schema_version=WORKLOAD_PROJECTION, **identity,
                                                     input_sha256=source_hash, files=files))
    manifest = dict(schema_version=PACKAGE_SCHEMA, package_id=package_id,
                    producer={'name': WORKLOAD_PRODUCER, 'version': '1'}, identity=identity,
                    trace_provenance=dict(provenance, trace_kind='trace_package'),
                    upstream_manifest=_reference('upstream_manifest.json', payloads['upstream_manifest.json']),
                    entry_trace=dict(boundary='S0', trace_kind='s0_workload',
                                     **_reference('entry_trace.json', payloads['entry_trace.json'])),
                    artifacts=[dict(semantic_role=role, **_reference(f'semantic/{role}.json',
                                    payloads[f'semantic/{role}.json'])) for role in ROLES])
    payloads['trace_package.json'] = encode(manifest)
    output.mkdir()
    for name, content in payloads.items():
        dest = output / name
        dest.parent.mkdir(exist_ok=True)
        dest.write_bytes(content)
    # Retain the convenient materialized entry in the run directory.
    entry_path.write_bytes(payloads['entry_trace.json'])
    return output / 'trace_package.json'


def _safe_path(root, name):
    require(isinstance(name, str) and name, 'package reference requires a path')
    relative = Path(name)
    require(not relative.is_absolute() and relative.parts and '..' not in relative.parts,
            'package reference escapes its directory')
    path = root
    for part in relative.parts:
        path = path / part
        require(not path.is_symlink(), 'package snapshot cannot contain referenced symlinks')
    require(path.is_file(), f'missing package file: {name}')
    return path


def _sha(reference):
    value = reference.get('sha256')
    require(isinstance(value, str), 'package reference requires SHA-256')
    value = value.removeprefix('sha256:')
    require(len(value) == 64 and all(c in '0123456789abcdef' for c in value), 'invalid package SHA-256')
    return value


def _copy_sealed_projection(path, output, raw, manifest, expected_schemas):
    root = path.parent
    wrapper_ref = manifest['upstream_manifest']
    wrapper_path = _safe_path(root, wrapper_ref['path'])
    wrapper_raw = read_file(root, wrapper_ref['path'], MAX_MANIFEST_BYTES)
    require(digest(wrapper_raw) == _sha(wrapper_ref), 'upstream manifest digest mismatch')
    wrapper = decode(wrapper_raw)
    require(wrapper.get('schema_version') in expected_schemas and
            all(wrapper.get(k) == manifest['identity'][k] for k in ('experiment_id', 'physical_run_id')),
            'sealed projection source identity mismatch')
    references = {}
    for row in wrapper['files']:
        name = row['path']
        require(name not in references, 'duplicate sealed projection path')
        references[name] = _sha(row)
    for ref in (manifest['entry_trace'], *manifest['artifacts']):
        require(references.get(ref['path']) == _sha(ref),
                f'projection execution input missing or disagrees with the seal: {ref["path"]}')
    require(not references.keys() & {path.name, wrapper_ref['path']}, 'recursive projection seal')
    provisional = []
    bytes_to_copy = len(raw) + len(wrapper_raw)
    for name, expected in references.items():
        src = _safe_path(root, name)
        size = src.stat().st_size
        require(size <= MAX_BYTES, f'sealed projection exceeds the per-file limit: {name}')
        bytes_to_copy += size
        provisional.append((src, src.relative_to(root), expected, size))
    require(bytes_to_copy <= shutil.disk_usage(output.parent).free,
            'insufficient disk space for the sealed Trace snapshot')
    output.mkdir()
    for src, rel, expected, size in provisional:
        dest = output / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        hasher = sha256()
        with src.open('rb') as reader, dest.open('xb') as writer:
            while chunk := reader.read(1024**2):
                size -= len(chunk)
                require(size >= 0, f'sealed projection file grew: {rel}')
                hasher.update(chunk)
                writer.write(chunk)
        require(size == 0 and hasher.hexdigest() == expected, f'sealed projection digest mismatch: {rel}')
    wrapper_target = output / wrapper_path.relative_to(root)
    wrapper_target.parent.mkdir(parents=True, exist_ok=True)
    wrapper_target.write_bytes(wrapper_raw)
    (output / path.name).write_bytes(raw)


def snapshot_package(path, output):
    """Copy immutable execution inputs and verify all referenced v2 evidence."""
    raw = read_file(path.parent, path.name, MAX_MANIFEST_BYTES)
    manifest = decode(raw)
    producer = manifest.get('producer', {})
    versions = SEALED_PROJECTIONS.get(producer.get('name'))
    if versions:
        schemas = versions.get(producer.get('version'))
        require(schemas, 'unsupported sealed projection producer version')
        _copy_sealed_projection(path, output, raw, manifest, schemas)
    else:
        files = list(path.parent.rglob('*'))
        require(not any(p.is_symlink() for p in files), 'package snapshot cannot contain symlinks')
        require(sum(p.stat().st_size for p in files if p.is_file()) <= 256 * 1024**2,
                'package snapshot exceeds CPU intake byte budget')
        shutil.copytree(path.parent, output)
    return output / path.name
