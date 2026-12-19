import json
import os
import hashlib
import re
from pathlib import Path
import shutil
import stat
import time

root = Path(r'C:\whim-port-20261218')
source = root / 'a11'
keep = {'cmake-build-windows-arm64-python-dev', 'cmake-build-windows-x64-python-dev', 'cmake-build-windows-arm64-release'}
output = root / 'cleanup-builds-20261219-1.json'
assert not output.exists()
plan = []
for path in source.iterdir():
    if path.is_dir() and path.name.startswith('cmake-build-') and path.name not in keep:
        if (path / 'CMakeCache.txt').is_file():
            plan.append(path)
plan.append(source / 'build')
record = {'started_unix_ns': time.time_ns(), 'free_before': shutil.disk_usage(root).free, 'preserved_builds': sorted(keep), 'removed': [], 'failed': [], 'referenced': [], 'retained_archives': []}

def recover(function, path, error):
    info = os.lstat(path)
    if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise error
    if not isinstance(error, PermissionError) or not info.st_file_attributes & stat.FILE_ATTRIBUTE_READONLY:
        raise error
    os.chmod(path, stat.S_IREAD | stat.S_IWRITE)
    function(path)

references = []
for name in keep:
    for filename in ('CMakeCache.txt', 'build.ninja', 'compile_commands.json'):
        candidate = source / name / filename
        if candidate.is_file():
            normalized = re.sub('/+', '/', candidate.read_text(encoding='utf-8', errors='replace').replace(chr(92), '/')).casefold()
            references.append((candidate, normalized))
for path in plan:
    if not path.exists():
        continue
    assert path.parent == source and path.name not in keep
    assert not path.is_symlink() and not path.is_junction()
    used_by = [str(file) for file, text in references if path.as_posix().casefold() + '/' in text]
    if used_by:
        record['referenced'].append({'path': str(path), 'used_by': used_by})
        print('Preserved dependency of current builds:', path.name, flush=True)
        continue
    if path.name == 'build':
        for wheel in path.rglob('*.whl'):
            digest = hashlib.file_digest(wheel.open('rb'), 'sha256').hexdigest()
            destination = root / 'retained-windows-artifacts' / digest[:12] / wheel.name
            destination.parent.mkdir(parents=True, exist_ok=True)
            if not destination.exists(): shutil.copy2(wheel, destination)
            record['retained_archives'].append({'original': str(wheel), 'retained': str(destination), 'sha256': digest})
    try:
        shutil.rmtree(path, onexc=recover)
        record['removed'].append(str(path))
        print('Removed obsolete build:', path.name, flush=True)
    except OSError as error:
        record['failed'].append({'path': str(path), 'error': str(error)})
        print('Cleanup incomplete:', path.name, type(error).__name__, flush=True)
    record['free_after'] = shutil.disk_usage(root).free
    output.write_text(json.dumps(record, indent=2))
record['finished_unix_ns'] = time.time_ns()
record['free_after'] = shutil.disk_usage(root).free
output.write_text(json.dumps(record, indent=2))
print(json.dumps({'reclaimed_GiB': (record['free_after']-record['free_before'])/2**30, 'free_GiB': record['free_after']/2**30, 'removed': len(record['removed']), 'failed': len(record['failed'])}))
