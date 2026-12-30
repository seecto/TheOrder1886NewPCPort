#!/usr/bin/env python3
"""Golden fixture helper: what a release's `order1886.py` hands the runtime for one command line.

Follows `main()` up to the start of the runtime. It starts no process and prepares no game image;
the only files written are in the temporary state folder. Run with `-I -B` so that nothing is
written beside the port's sources. Request on stdin, answer on stdout, both JSON."""
import json
import sys
from pathlib import Path


def main():
    request = json.load(sys.stdin)
    sys.path.insert(0, request['port'])
    import order1886 as port

    user = Path(request['state']).resolve()
    args = port.argument_parser().parse_args(request['argv'])
    args.temporal = port.resolve_temporal(args.temporal, args.runtime)
    disabled, _ = port.post_effect_selection(vars(args))
    for kind in ('keyboard', 'controller'):
        setattr(args, kind + '_bindings', json.loads(getattr(args, kind + '_bindings')))
    port.write_runtime_config(user, vars(args))
    env = port.runtime_environment(args.runtime, user, vars(args), inherited=request['inherited'])

    def plain(value):
        if isinstance(value, Path):
            value = str(value)
        if isinstance(value, str):
            return value.replace(str(user), '<STATE>')
        return value

    # The state folder and the game folder are inputs of the request, not results.
    settings = {key: plain(value) for key, value in vars(args).items()
                if key not in ('game_dir', 'runtime', 'state_dir', 'mods_dir')}
    json.dump({
        'arguments': settings,
        'disabled_effects': disabled,
        'environment': {key: plain(value) for key, value in env.items() if key.startswith('ORDER1886_')},
        'runtime_ini': (user / 'runtime.ini').read_text(encoding='utf-8').splitlines(),
    }, sys.stdout, sort_keys=True)


if __name__ == '__main__':
    main()
