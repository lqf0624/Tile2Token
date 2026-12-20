#!/usr/bin/env python3
"""CPU-only process envelope. wait4 RSS belongs to this child, not previous runs."""
import argparse
import json
import os
import resource
import signal
import time
from pathlib import Path



def inherited_limit(kind, soft, hard):
    """Nested launchers may tighten, but never raise their parent's limits."""
    current_soft, current_hard = resource.getrlimit(kind)
    if current_hard != resource.RLIM_INFINITY:
        hard = min(hard, current_hard)
    if current_soft != resource.RLIM_INFINITY:
        soft = min(soft, current_soft)
    return min(soft, hard), hard


def run(argv, output, seconds=60, memory_mb=2048, core=None):
    output = Path(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    address_limit = inherited_limit(resource.RLIMIT_AS, memory_mb * 1024**2, memory_mb * 1024**2)
    cpu_limit = inherited_limit(resource.RLIMIT_CPU, seconds, seconds + 1)
    start = time.monotonic()
    pid = os.fork()
    if pid == 0:
        try:
            os.setsid()  # owned command group: descendants share the resource envelope
            # Capture setup failures too: callers read these files on any nonzero exit.
            with open(str(output) + '.stdout', 'w') as f, open(str(output) + '.stderr', 'w') as e:
                os.dup2(f.fileno(), 1)
                os.dup2(e.fileno(), 2)
                allowed = os.sched_getaffinity(0)
                selected = min(allowed) if core is None else core
                if selected not in allowed:
                    raise ValueError(f'CPU {selected} is outside inherited affinity {sorted(allowed)}')
                os.sched_setaffinity(0, {selected})
                os.nice(19)
                resource.setrlimit(resource.RLIMIT_AS, address_limit)
                resource.setrlimit(resource.RLIMIT_CPU, cpu_limit)
                signal.alarm(seconds + 5)
                os.execvp(argv[0], argv)
        except Exception as exc:
            os.write(2, str(exc).encode())
            os._exit(127)
    _, status, usage = os.wait4(pid, 0)
    # A killed launcher can leave compilers/children running. Only this newly
    # created command group is terminated; never target the caller's group.
    try:
        os.killpg(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    selected = min(os.sched_getaffinity(0)) if core is None else core
    receipt = {
        'argv': argv,
        'returncode': os.waitstatus_to_exitcode(status),
        'wall_seconds': time.monotonic() - start,
        'peak_rss_kib': usage.ru_maxrss,
        'user_seconds': usage.ru_utime,
        'system_seconds': usage.ru_stime,
        'execution_cpu_cores': 1,
        'cpu_affinity': selected,
        'memory_limit_mb': address_limit[0] / 1024**2,
        'cpu_seconds_limit': cpu_limit[0],
        'resource_limits': {'address_space_bytes': address_limit, 'cpu_seconds': cpu_limit},
        'requested_limits': {'memory_mb': memory_mb, 'cpu_seconds': seconds, 'cpu_affinity': core},
    }
    output.write_text(json.dumps(receipt, indent=2) + '\n')
    return receipt


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--receipt', required=True)
    parser.add_argument('--seconds', type=int, default=60)
    parser.add_argument('command', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    cmd = args.command[1:] if args.command[:1] == ['--'] else args.command
    receipt = run(cmd, args.receipt, args.seconds)
    print(json.dumps(receipt))
    return receipt['returncode']


if __name__ == '__main__':
    raise SystemExit(main())
