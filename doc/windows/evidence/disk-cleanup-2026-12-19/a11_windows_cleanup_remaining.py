import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import time

root = Path(r'C:\whim-port-20261218')
output = root / 'cleanup-remaining-20261219-1.json'
assert not output.exists()
archive = root / 'cleanup-retained-sources-1'
assert archive.is_dir()
plan = [root / 'LLVM-21.1.8-woa64.exe']
for directory in root.iterdir():
    if not directory.is_dir() or directory.is_junction() or directory.is_symlink():
        continue
    if directory.name.startswith('stack-'):
        plan.extend(file for file in directory.iterdir() if file.is_file() and file.suffix.lower() in {'.exe', '.obj', '.pdb', '.lib', '.exp', '.ilk'})
    for evidence in (directory, directory / 'desktop'):
        temporary = evidence / 'temp'
        if (evidence / 'result.json').is_file() and temporary.is_dir() and not temporary.is_junction() and not temporary.is_symlink():
            plan.append(temporary)

metadata = []
for build in ('cmake-build-windows-arm64-python-dev', 'cmake-build-windows-x64-python-dev', 'cmake-build-windows-arm64-release'):
    for name in ('CMakeCache.txt', 'build.ninja', 'compile_commands.json'):
        file = root / 'a11' / build / name
        if file.is_file():
            metadata.append(file.read_text(encoding='utf-8', errors='replace').replace(chr(92), '/').replace('//', '/').casefold())
for file in plan:
    assert all(file.as_posix().casefold() not in text for text in metadata), file
assert (root / 'tools/llvm-21.1.8/.a11-llvm.json').is_file()
assert (root / 'llvm-verified-archives/clang+llvm-21.1.8-aarch64-pc-windows-msvc.tar.xz').is_file()

record = {'started_unix_ns': time.time_ns(), 'free_before': shutil.disk_usage(root).free, 'removed': [], 'failed': []}
def recover(function, path, error):
    info = os.lstat(path)
    if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise error
    if not isinstance(error, PermissionError) or not info.st_file_attributes & stat.FILE_ATTRIBUTE_READONLY:
        raise error
    os.chmod(path, stat.S_IREAD | stat.S_IWRITE)
    function(path)

for file in plan:
    if not file.exists():
        continue
    try:
        if file.is_dir():
            for directory, children, names in os.walk(file, followlinks=False):
                children[:] = [name for name in children if not (Path(directory) / name).is_junction() and not (Path(directory) / name).is_symlink()]
                for name in names:
                    candidate = Path(directory) / name
                    info = candidate.lstat()
                    if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                        continue
                    if candidate.suffix.lower() in {'.py', '.flow', '.cc', '.h', '.json', '.toml', '.cmake', '.log', '.txt'} and info.st_size <= 131072:
                        retained = archive / candidate.relative_to(root)
                        retained.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copyfile(candidate, retained)
            shutil.rmtree(file, onexc=recover)
        else:
            file.unlink()
        record['removed'].append(str(file))
    except OSError as error:
        record['failed'].append({'path': str(file), 'error': str(error)})
record['finished_unix_ns'] = time.time_ns()
record['free_after'] = shutil.disk_usage(root).free
record['retained_artifacts'] = []
for name in ('wheelhouse-arm64-final-2', 'wheelhouse-x64-final-2', 'sdk-arm64-final-2'):
    for file in (root / name).iterdir():
        if file.is_file() and file.suffix.lower() in {'.whl', '.zip'}:
            with file.open('rb') as stream:
                digest = hashlib.file_digest(stream, 'sha256').hexdigest()
            record['retained_artifacts'].append({'path': str(file), 'bytes': file.stat().st_size, 'sha256': digest})
output.write_text(json.dumps(record, indent=2))
print(json.dumps({'removed': len(record['removed']), 'failed': len(record['failed']), 'free_GiB': record['free_after'] / 2**30, 'retained_artifacts': len(record['retained_artifacts'])}))
assert not record['failed']
