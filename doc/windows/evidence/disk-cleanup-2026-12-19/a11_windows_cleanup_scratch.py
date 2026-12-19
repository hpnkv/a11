import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import time

root=Path(r'C:\whim-port-20261218')
output=root/'cleanup-scratch-20261219-1.json'
assert not output.exists()
archive=root/'cleanup-retained-sources-1'
assert archive.is_dir()
record={'started_unix_ns':time.time_ns(),'free_before':shutil.disk_usage(root).free,'removed':[],'failed':[],'sources_retained':0}
plan=[]

def add(path):
    if path.is_dir() and not path.is_junction() and not path.is_symlink():
        plan.append(path)

for name in ('deps-arm64','deps-x64'):
    prefix=root/name
    assert (prefix/'lib/mxc_ffi.lib').is_file()
    for sub in ('.build/vcpkg/buildtrees','.build/vcpkg/packages','.build/vcpkg/downloads/tools','.build/boost_1_90_0/bin.v2'):
        add(prefix/sub)
    for source in (prefix/'.build/mxc').glob('mxc-*'):
        add(source/'src/target')
add(root/'mxc-psec/src/target')
for base in list(root.iterdir()):
    if not base.is_dir() or base.is_junction() or base.is_symlink(): continue
    if base.name.startswith('sdk-'):
        for sub in ('relocated SDK','stage'):
            path=base/sub
            if (path/'lib/cmake/a11/a11Config.cmake').is_file(): add(path)
    for evidence in (base,base/'desktop'):
        if not any((evidence/marker).is_file() for marker in ('junit.xml','pytest.log','result.json','invocation.json')): continue
        for name in ('tmp','pytest-temp','cache'):
            add(evidence/name)
        if base.name.startswith('wheel-'):
            for package in evidence.glob('relocated A11*'): add(package)
            add(evidence/'stage')

# The installed WinFib comparator is no longer used by the three retained builds.
comparison=root/'deps-arm64-winfib'
referenced=False
for name in ('cmake-build-windows-arm64-python-dev','cmake-build-windows-x64-python-dev','cmake-build-windows-arm64-release'):
    for file in ('CMakeCache.txt','build.ninja','compile_commands.json'):
        text=(root/'a11'/name/file).read_text(encoding='utf-8',errors='replace').replace(chr(92),'/').replace('//','/').casefold()
        if comparison.as_posix().casefold()+'/' in text: referenced=True
if not referenced: add(comparison)

# These experiments retain their sources, command records and results.
for base in root.iterdir():
    if not base.is_dir() or not base.name.startswith(('stack-malloc-baseline-','stack-pool256-','stack-hook-prototype-')): continue
    if base.is_junction() or base.is_symlink(): continue
    add(base/'CMakeFiles')
    for path in base.glob('*'):
        if path.is_file() and path.suffix.lower() in {'.obj','.pdb','.exe','.lib','.exp','.ilk'}:
            plan.append(path)

fresh=root/('fresh LLVM '+chr(0x96ea)+' 1')
if (root/'fresh-llvm-manifest-5.json').is_file() and (root/'tools/llvm-21.1.8/bin/python311.dll').is_file(): add(fresh)

# Retain the last audited C++ SDK archive and every wheel archive.
sdk=root/'sdk-arm64-final-2/a11-cpp-0.10.1-windows-arm64.zip'
with sdk.open('rb') as stream: digest=hashlib.file_digest(stream,'sha256').hexdigest()
assert digest=='b7efcd6fa963cce091c802e16479e6c5f8450127ad3a7a4f042c38043ff78e40'
record['retained_sdk']={'path':str(sdk),'sha256':digest}

# Deduplicate nested deletion roots.
selected=[]
for path in sorted(set(plan),key=lambda p:len(p.parts)):
    if not any(path.is_relative_to(parent) for parent in selected): selected.append(path)


def recover(function,path,error):
    info=os.lstat(path)
    if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT: raise error
    if not isinstance(error,PermissionError) or not info.st_file_attributes & stat.FILE_ATTRIBUTE_READONLY: raise error
    os.chmod(path,stat.S_IREAD|stat.S_IWRITE)
    function(path)


def retain_sources(path):
    if not path.is_dir(): return
    stack=[path]
    while stack:
        directory=stack.pop()
        try:
            with os.scandir(directory) as entries:
                for entry in entries:
                    try:
                        info=entry.stat(follow_symlinks=False)
                        if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT: continue
                        if stat.S_ISDIR(info.st_mode):
                            if entry.name not in {'.git','__pycache__','bin.v2','target','CMakeFiles'}: stack.append(Path(entry.path))
                            continue
                        file=Path(entry.path)
                        if file.suffix.lower() in {'.py','.flow','.cc','.h','.json','.toml','.cmake','.log','.txt'} and info.st_size<=131072:
                            destination=archive/file.relative_to(root)
                            destination.parent.mkdir(parents=True,exist_ok=True)
                            shutil.copyfile(file,destination)
                            record['sources_retained']+=1
                    except OSError: pass
        except OSError: pass

for path in selected:
    assert path.is_relative_to(root) and path!=root and path!=root/'a11'
    if not path.exists():continue
    try:
        # Original dependency sources remain; only generated compiler outputs
        # are removed there. Preserve repro files from installed test fixtures.
        if not path.is_relative_to(root/'deps-arm64') and not path.is_relative_to(root/'deps-x64') and path!=comparison and path!=fresh:
            retain_sources(path)
        if path.is_dir(): shutil.rmtree(path,onexc=recover)
        else: path.unlink()
        record['removed'].append(str(path))
        print(json.dumps({'removed':str(path.relative_to(root))}),flush=True)
    except OSError as error:
        record['failed'].append({'path':str(path),'error':str(error)})
        print(json.dumps({'incomplete':str(path.relative_to(root)),'reason':type(error).__name__}),flush=True)
    record['free_after']=shutil.disk_usage(root).free
    output.write_text(json.dumps(record,indent=2))
record['finished_unix_ns']=time.time_ns()
record['free_after']=shutil.disk_usage(root).free
output.write_text(json.dumps(record,indent=2))
print(json.dumps({'reclaimed_GiB':(record['free_after']-record['free_before'])/2**30,'free_GiB':record['free_after']/2**30,'removed':len(record['removed']),'failed':len(record['failed']),'sources_retained':record['sources_retained']}))
