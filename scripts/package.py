#!/usr/bin/env python3
"""Package a committed source snapshot, optional tested Linux binary, and verifiable manifest."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import subprocess
import zipfile

ROOT = Path(__file__).resolve().parents[1]


def git(*args):
    return subprocess.check_output(['git', '-C', str(ROOT), *args])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path, default=ROOT / 'dist/ModelGate-release.zip')
    parser.add_argument('--binary', type=Path)
    parser.add_argument('--base', default='6446d20')
    args = parser.parse_args()
    if git('status', '--porcelain').strip():
        raise SystemExit('Commit the reviewed working tree before packaging.')
    commit = git('rev-parse', 'HEAD').decode().strip()
    source = git('archive', '--format=zip', '--prefix=ModelGate/', commit)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    manifest = {'commit': commit, 'base': args.base,
                'git_log': git('log', '--format=%h %s', args.base + '..HEAD').decode().splitlines(),
                'changed_files': git('diff', '--name-status', args.base, 'HEAD').decode().splitlines(),
                'files': {}, 'binary': None,
                'excluded': ['docs/validation/', 'docs/round2/validation/'],
                'evidence_note': 'Historical raw validation output remains in Git; release contains the reviewed reports.'}
    manifest['included_from_excluded'] = ['docs/validation/README.md']
    with zipfile.ZipFile(io.BytesIO(source)) as src, zipfile.ZipFile(args.output, 'w', zipfile.ZIP_DEFLATED) as dst:
        for info in src.infolist():
            relative = info.filename.removeprefix('ModelGate/')
            if (relative not in manifest['included_from_excluded']
                    and any(relative.startswith(path) for path in manifest['excluded'])):
                continue
            data = src.read(info.filename)
            dst.writestr(info, data)
            if not info.is_dir():
                manifest['files'][info.filename] = hashlib.sha256(data).hexdigest()
        if args.binary:
            data = args.binary.read_bytes()
            name = 'ModelGate/bin/modelgate-linux-x86_64'
            info = zipfile.ZipInfo(name)
            info.external_attr = 0o100755 << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            dst.writestr(info, data)
            manifest['binary'] = {'path': name, 'sha256': hashlib.sha256(data).hexdigest(),
                                  'runtime': 'Linux x86_64; requires system curl/OpenSSL/hiredis/MySQL libraries'}
            manifest['files'][name] = manifest['binary']['sha256']
        dst.writestr('ModelGate/DELIVERY_MANIFEST.json', json.dumps(manifest, indent=2, ensure_ascii=False) + '\n')
    digest = hashlib.sha256(args.output.read_bytes()).hexdigest()
    args.output.with_suffix('.zip.sha256').write_text(digest + '  ' + args.output.name + '\n')
    print(json.dumps({'zip': str(args.output), 'sha256': digest, 'commit': commit,
                      'entries': len(manifest['files']) + 1}, indent=2))


if __name__ == '__main__':
    main()
