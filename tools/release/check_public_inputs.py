"""Offline checks for the standalone CPU tree. Never load workload code."""
import ast
import json
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]


def check_imports(paths, read):
    files = set(paths)
    for path in files:
        if path == 'scripts/tilesight_backend.py':
            raise ValueError('optional adapter in CPU package')
        for node in ast.walk(ast.parse(read(path), filename=path)):
            if isinstance(node, ast.Import):
                names = [alias.name for alias in node.names]
            elif isinstance(node, ast.ImportFrom):
                names = [node.module] if node.module else [alias.name for alias in node.names]
            else:
                continue
            for name in names:
                level = getattr(node, 'level', 0)
                if not level and name.split('.')[0] in sys.stdlib_module_names:
                    continue
                root = Path(path).parent
                if level:
                    if level > len(root.parts):
                        raise ValueError(f'{path}:{node.lineno}: invalid relative import')
                    root = root.parents[level - 2] if level > 1 else root
                elif path.startswith('scripts/'):
                    root = Path('scripts')
                module = root.joinpath(*name.split('.'))
                if not {str(module) + '.py', str(module / '__init__.py')} & files:
                    raise ValueError(f'{path}:{node.lineno}: missing or external import: {name}')
    return len(files)


def check_docs(root):
    samples = []
    for filename in ('README.md', 'README.zh-CN.md'):
        text = (root / filename).read_text(encoding='utf-8')
        for a, b in re.findall(r'(?:src|srcset|href)="([^"]+)"|\]\(([^)]+)\)', text):
            target = a or b
            if target.startswith('#'):
                if f'name="{target[1:]}"' not in text:
                    raise ValueError(f'{filename}: missing anchor {target}')
            elif not (root / target).is_file():
                raise ValueError(f'{filename}: missing offline link {target}')
        samples.append(re.findall(r'^\x60{3}(\w+)\n(.*?)^\x60{3}', text, re.S | re.M))
    if not samples[0] or samples[0] != samples[1]:
        raise ValueError('English and Chinese examples must match')
    for svg in (root / 'assets').glob('*.svg'):
        ET.parse(svg)


def main():
    files = [p.relative_to(ROOT).as_posix() for tree in ('scripts', 'tools/release', 'tools/validation', 'collectives')
             for p in (ROOT / tree).rglob('*.py')]
    count = check_imports(files, lambda path: (ROOT / path).read_bytes())
    specs = json.loads((ROOT / 'profiles/gpu_specs.v1.json').read_bytes())['entries']
    if not specs or len({row['id'] for row in specs}) != len(specs):
        raise ValueError('missing or duplicate GPU spec')
    for row in specs:
        source = row['source']
        if (row['calibration_status'] != 'spec_only' or not source['section']
                or not source['accessed'] or not source['url'].startswith('https://')):
            raise ValueError('missing provenance or mislabeled GPU spec: ' + row['id'])
    check_docs(ROOT)
    for path in (ROOT / 'profiles/models').glob('*.json'):
        public = json.loads(path.read_bytes())
        if public['schema'] != 'tile2token.model-profile.v1':
            raise ValueError(f'unknown model schema: {path.name}')
        if set(public['target']) != {'engine_type', 'engine_semantic_version', 'requested_features',
                                    'runtime_config', 'dense_execution'}:
            raise ValueError(f'unexpected model fields: {path.name}')
        if 'decode_route_population_hex' in public['target']['dense_execution'].get('moe_des', {}):
            raise ValueError(f'raw route samples: {path.name}')
    print(f'{count} Python files, {len(specs)} specification records and bilingual examples checked.')


if __name__ == '__main__':
    main()
