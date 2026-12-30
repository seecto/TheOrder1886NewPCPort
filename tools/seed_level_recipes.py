"""CPU-only, compatible recipe seeding. Dry run unless --apply; never runs the game."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import time

REPO=Path(__file__).resolve().parents[1]
ENGINEERING=Path(os.environ.get('ORDER1886_ENGINEERING', 'engineering'))
GIT=r'C:\Program Files\Git\cmd\git.exe' if os.name=='nt' else 'git'


def run_owned(command,env,seconds):
    spec=importlib.util.spec_from_file_location('seed_memory_guards',ENGINEERING/'benchmark-launch.py')
    bench=importlib.util.module_from_spec(spec);spec.loader.exec_module(bench)
    memory=bench.memory()
    if memory['free_phys_mib']<4096 or memory['free_commit_mib']<5120:
        raise ValueError('Initial memory headroom guard')
    # Forward the wrapper's pipes explicitly. On Windows the native child's
    # report and errors can otherwise disappear when the caller captures them.
    process=subprocess.Popen(command,env=env,cwd=REPO,stdout=sys.stdout,stderr=sys.stderr)
    started=time.monotonic()
    while process.poll() is None:
        memory=bench.memory()
        reason=('memory guard' if memory['free_phys_mib']<3072 or memory['free_commit_mib']<4096
                else 'time guard' if time.monotonic()-started>=seconds else None)
        if reason:
            if process.poll() is None: process.kill() # owned handle only; tool has no children
            process.wait(timeout=15)
            raise ValueError('Seed stopped by '+reason+'; existing data preserved, indexes publish last')
        time.sleep(.2)
    return process.wait(timeout=15)


def plain_state(value):
    path=Path(value).absolute()
    if '..' in path.parts: raise ValueError('State paths must not contain ..')
    for item in (path,*path.parents):
        try: attributes=item.lstat()
        except FileNotFoundError: continue
        if item.is_symlink() or getattr(attributes,'st_file_attributes',0)&0x400:
            raise ValueError('Redirected state path refused')
    path=path.resolve(strict=True)
    if not path.is_relative_to((ENGINEERING/'runs').resolve()) or not path.is_dir():
        raise ValueError('Use an existing private state below engineering/runs')
    return path


def main(argv=None):
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-state',required=True,type=Path)
    parser.add_argument('--merge-level',help='Merge the selected native level from recorded visits')
    parser.add_argument('--visit-state',type=Path,action='append',default=[],
                        help='Additional compatible recorded state for --merge-level (repeatable)')
    parser.add_argument('--player-state',type=Path,help='Required for --merge-level')
    parser.add_argument('--abi',default='native-ps4-v1')
    parser.add_argument('--feature',required=True,help='Exact native cache folder, including coverage mode')
    parser.add_argument('--compatibility',required=True,help='Exact sbN-smN-pkN recipe directory')
    parser.add_argument('--apply',action='store_true')
    parser.add_argument('--seconds',type=int,choices=range(1,601),default=600,
                        help='Bounded CPU data-job timeout; complete campaign copies can exceed two minutes')
    args=parser.parse_args(argv)
    if args.merge_level is not None and not args.player_state:
        raise ValueError('An explicit destination is required for --merge-level')
    source=plain_state(args.source_state);player=plain_state(args.player_state or ENGINEERING/'runs/rtx-player')
    if args.visit_state and not args.merge_level:
        raise ValueError('--visit-state requires --merge-level')
    if args.merge_level is not None and not args.merge_level:
        raise ValueError('Empty merge level')
    visits=[plain_state(path) for path in args.visit_state]
    roots=[player,source,*visits]
    for i,path in enumerate(roots):
        for prior in roots[:i]:
            if path.is_relative_to(prior) or prior.is_relative_to(path):
                raise ValueError('Source and player states must be separate, including all visits')
    head=subprocess.check_output([GIT,'rev-parse','HEAD'],cwd=REPO,text=True).strip()
    if subprocess.check_output([GIT,'status','--porcelain'],cwd=REPO,text=True).strip():
        raise ValueError('Seed tool source must be clean and committed')
    binary=REPO/'out/gpu'/('order-level-recipes-seed.exe' if os.name=='nt' else 'order-level-recipes-seed')
    identity=json.loads(binary.with_suffix('.build.json').read_text())
    digest=hashlib.sha256(binary.read_bytes()).hexdigest()
    if (identity.get('source_commit')!=head or identity.get('sha256')!=digest or
            identity.get('cpu_checks_passed') is not True):
        raise ValueError('Exact CPU-tested seed binary required; run check_continue_recipes_components.py')
    command=[str(binary),'--source-state',str(source),'--player-state',str(player),
             '--abi',args.abi,'--feature',args.feature,'--compatibility',args.compatibility]
    if args.merge_level:
        command.extend(['--merge-level',args.merge_level])
        for path in visits: command.extend(['--visit-state',str(path)])
    if args.apply: command.append('--apply')
    env={k:v for k,v in os.environ.items() if not k.upper().startswith('ORDER1886_')}
    env['PATH']=str(ENGINEERING/'tools/msys64/clang64/bin')+os.pathsep+env.get('PATH','')
    # Native tool owns all OS state locks for validation/copy/publication.
    # No shell, game launcher, Vulkan instance, forced stop or compatibility override.
    return run_owned(command,env,args.seconds)


if __name__=='__main__':
    try: raise SystemExit(main())
    except (OSError,ValueError,subprocess.SubprocessError) as error:
        raise SystemExit('Recipe seed refused: '+str(error))
