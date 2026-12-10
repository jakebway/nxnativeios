"""nxnativeios: run nxnative's build scripts on an iPhone, where no process can start another.

install() replaces subprocess.Popen (subprocess.run / check_output / call use it) with InProcess, which runs
each command in this process:

  python <script> args      the script, through runpy, one at a time (sys.argv / stdout / environ / cwd swapped)
  .../nx_extract, .../dmsh_xlate   NxTools.framework (nx_extract_main, dmsh_xlate_main)
  .../spirv-cross           SpirvCross.framework (spirv_cross_main); MSL meant for stdout goes through a temporary --output file
  xcrun ... metal / metallib   no compiler on the phone: the MSL source is written where the library goes
                            (nvn_mtl.m, patch 0002, compiles it on the device); other xcrun queries get fixed answers
  zstd -d -c                compression.zstd
  sysctl, xcode-select      fixed answers for an arm64 device

and multiprocessing pools with ThreadPool below (threads, no multiprocessing machinery): iOS has no fork.
Anything else fails with exit code 127 and says so.
"""
import time
import json, re, contextlib, ctypes, io, os, runpy, shutil, subprocess, sys, tempfile, threading, types

PIPE, STDOUT, DEVNULL = subprocess.PIPE, subprocess.STDOUT, subprocess.DEVNULL
_RealPopen = subprocess.Popen
_py_lock = threading.RLock()      # Python scripts share sys.argv / sys.stdout / os.environ / cwd: one at a time
_tool_locks = {}                  # NxTools' tools share Console: one call at a time per framework
FAST_UNTIL = 0.0
LOG = None                        # optional callable(line): every line any command prints, as it comes (the app's live log)
FRAMEWORKS = os.environ.get('NXB_FRAMEWORKS') or os.path.join(os.path.dirname(sys.executable), 'Frameworks')
METAL_VERSION = 'nxnativeios on-device Metal (MSL compiled at run time)'


class Result(Exception):
    def __init__(self, code): self.code = code


class _Sink(io.TextIOBase):
    """A text stream that collects what a command writes (and passes whole lines to LOG)."""
    def __init__(self): self.buf = io.StringIO(); self.line = ''
    def writable(self): return True
    def write(self, s):
        self.buf.write(s)
        if LOG:
            self.line += s
            *done, self.line = self.line.split('\n')
            for l in done: LOG(l)
        return len(s)
    def flush(self): pass
    @property
    def encoding(self): return 'utf-8'
    def fileno(self): raise io.UnsupportedOperation('fileno')
    def value(self): return self.buf.getvalue()


# ---- native tools ----
_LOGFN = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_void_p)
_libs = {}

def _lib(framework):
    if framework not in _libs:
        p = os.path.join(FRAMEWORKS, f'{framework}.framework', framework)
        if not os.path.exists(p): p = os.path.join(FRAMEWORKS, f'lib{framework}.dylib')   # a test outside the app: NXB_FRAMEWORKS holds plain dylibs
        _libs[framework] = ctypes.CDLL(p)
    return _libs[framework]

def _nxtools(entry, args, out):
    lib = _lib('NxTools')
    f = getattr(lib, entry); f.restype = ctypes.c_int; f.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p), _LOGFN, ctypes.c_void_p]
    cb = _LOGFN(lambda s, c: out.write(s.decode('utf-8', 'replace') + '\n'))
    argv = (ctypes.c_char_p * max(1, len(args)))(*[os.fsencode(a) for a in args])
    with _tool_locks.setdefault('NxTools', threading.Lock()):
        return f(len(args), argv, cb, None)

def _spirv_cross(args, out):
    lib = _lib('SpirvCross')
    f = lib.spirv_cross_main; f.restype = ctypes.c_int; f.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p)]
    tmp = None
    if '--output' not in args and any(a.endswith('.spv') or os.path.isfile(a) for a in args) and '--revision' not in args:
        fd, tmp = tempfile.mkstemp(suffix='.metal'); os.close(fd); args = [*args, '--output', tmp]   # stdout is one per process: the MSL comes back through a file
    argv = (ctypes.c_char_p * (len(args) + 1))(b'spirv-cross', *[os.fsencode(a) for a in args])
    rc = f(len(args) + 1, argv)
    if tmp:
        try:
            if rc == 0: out.write(open(tmp, encoding='utf-8', errors='replace').read())
        finally: os.unlink(tmp)
    return rc


# ---- no Metal compiler on the phone ----
def _opt(args, name):
    return args[args.index(name) + 1] if name in args and args.index(name) + 1 < len(args) else None

def _xcrun(args, out, stdin, cwd=None):
    a = list(args)
    while a and a[0] in ('-sdk', '--sdk'): a = a[2:]
    if not a: return 1
    if a[0] in ('-f', '--find'): out.write(f'/nxnativeios/xcrun/{a[1]}\n'); return 0
    if a[0] == '--show-sdk-path': out.write('/nxnativeios/sdk\n'); return 0
    if a[0] in ('--show-sdk-version', '--show-sdk-build-version'): out.write('26.0\n'); return 0
    return _metal(a[0], a[1:], out, stdin, cwd)

def _metal(tool, a, out, stdin, cwd=None):
    tool = os.path.basename(tool)
    if '--version' in a: out.write(f'{METAL_VERSION}\n'); return 0
    dst = _opt(a, '-o')
    if tool == 'metal':
        if '-x' in a and _opt(a, '-x') == 'metal-header':   # a precompiled header: nothing to precompile
            open(dst, 'wb').close(); return 0
        if '-' in a: data = stdin if stdin is not None else b''   # the source on stdin (dmsh_pch._run)
        else:
            srcs = [x for x in a if x.endswith('.metal')]
            data = open(srcs[-1], 'rb').read()
        with open(dst, 'wb') as f: f.write(data)   # "AIR" = the MSL source
        return 0
    if tool == 'metallib':
        ins = [x for x in a if not x.startswith('-') and x != dst]
        if cwd: ins = [x if os.path.isabs(x) else os.path.join(cwd, x) for x in ins]   # vk_shaders.py links relative names from the folder of the AIR files
        if len(ins) == 1:
            shutil.copyfile(ins[0], dst)   # the "library" = the MSL source (the NVN chain links one AIR per library)
            return 0
        # several shaders (vk_shaders.py): an archive of their sources, "NXMSL1\n" then "<function>\t<bytes>\n<source>" each; the player compiles a shader when it first asks for it (hle_vk.m, patch 0006)
        with open(dst, 'wb') as f:
            f.write(b'NXMSL1\n')
            for x in ins:
                name = 'vk_' + re.sub(r'\.(macosx|iphoneos)\.air$', '', os.path.basename(x)); data = open(x, 'rb').read()
                f.write(f'{name}\t{len(data)}\n'.encode() + data)
        return 0
    out.write(f'[RED] nxnativeios: {tool} is not available on the phone\n'); return 127

def _sysctl(args, out):
    known = {'hw.optional.arm64': '1', 'sysctl.proc_translated': '0', 'hw.ncpu': str(os.cpu_count() or 1), 'hw.memsize': str(8 << 30)}
    k = args[-1]
    if k in known: out.write(known[k] + '\n'); return 0
    return 1

def _zstd(args, out_bin, stdin):
    import compression.zstd as z
    if '-d' in args:
        out_bin.write(z.decompress(stdin or b'')); return 0
    return 127


# ---- Python scripts ----
def _set_environ(want):
    """Make os.environ equal to want by changing only what differs: clearing and refilling it all frees and rebuilds the process's environment while the app's other threads read it."""
    for k in [k for k in os.environ if k not in want]: del os.environ[k]
    for k, v in want.items():
        if os.environ.get(k) != v: os.environ[k] = v


def _trim_memory():
    """After a script: what it freed goes back to the system now (a build is one long process; its memory is what iOS ends an app by)."""
    import gc
    try:
        gc.collect()
        ctypes.CDLL(None).malloc_zone_pressure_relief(None, 0)
    except Exception: pass


def _mark(line):
    """A position marker for the app's log only: never in the output a script reads"""
    global FAST_UNTIL
    if line.startswith('[py] leaving'): FAST_UNTIL = time.time() + 20   # the position sampler looks every 0.05 s for a while after a script ends
    if LOG: LOG(line)


# Modules that read the current game profile when they are imported (dmsh_facts: TABLE, the profile's shader_facts.tsv). A script runs in this process, so a module
# imported by an earlier build, or by another program of the same game, would keep that profile's path: it is imported afresh for each script
PROFILE_MODULES = ('dmsh_facts',)


def _python(args, out, env, cwd):
    a = list(args)
    while a and a[0] in ('-I', '-u', '-B', '-E', '-s', '-S', '-O'): a = a[1:]
    if not a: return 2
    if a[0] == '-c':
        code, argv = a[1], ['-c', *a[2:]]
        target = lambda: exec(compile(code, '<string>', 'exec'), {'__name__': '__main__'})
    elif a[0] == '-m':
        argv = [a[1], *a[2:]]; target = lambda: runpy.run_module(a[1], run_name='__main__', alter_sys=True)
    else:
        script = os.path.abspath(a[0]) if cwd is None else os.path.abspath(os.path.join(cwd, a[0]))
        argv = [script, *a[1:]]; target = lambda: runpy.run_path(script, run_name='__main__')
        if os.path.basename(script) == 'shader_split.py' and os.environ.get('NXB_SPLIT_MEM', '1') != '0':
            from . import splitmem   # the split keeps its shaders' code areas in a file, not in memory (a big game's are gigabytes)
            target = lambda: splitmem.run(script, LOG)
    if os.path.basename(a[0]) == 'cb_extent.py' and os.environ.get('NXB_FAST', '1') != '0':
        out.write(json.dumps({'ev': 'say', 'msg': 'fast build: the optional uniform-read table is skipped (it only speeds up games that update big uniform blocks; Settings turns it back on)'}) + '\n'); return 0
    _what = {'c1_guard.py': 'checking shader memory reads (several minutes, no counter)', 'cb_extent.py': 'measuring shader uniform reads (several minutes, no counter)'}.get(os.path.basename(a[0]))
    if _what: out.write(json.dumps({'ev': 'step', 'step': _what}) + '\n')
    with _py_lock:
        saved = (sys.argv, list(sys.path), dict(os.environ), os.getcwd())
        sys.argv = argv
        if argv and argv[0] not in ('-c',) and os.path.isfile(argv[0]): sys.path.insert(0, os.path.dirname(argv[0]))
        if env is not None: _set_environ(env)
        if cwd: os.chdir(cwd)
        for m in PROFILE_MODULES: sys.modules.pop(m, None)   # read the game profile when imported: the app's Python lives on between builds (and between a game's programs)
        code = 0
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                target()
            _mark('[py] script returned')
        except SystemExit as e:
            code = e.code if isinstance(e.code, int) else (0 if e.code is None else (out.write(f'{e.code}\n') and 1))
        except BaseException as e:
            import traceback; out.write(traceback.format_exc()); code = 1
        finally:
            _mark(f'[py] leaving with code {code}')
            _trim_memory()
            sys.argv, sys.path[:] = saved[0], saved[1]
            _set_environ(saved[2]); os.chdir(saved[3])
            _mark('[py] restored')
        return code


def _dispatch(args, out, out_bin, stdin, env, cwd):
    exe = os.path.basename(str(args[0]))
    rest = [os.fspath(x) for x in args[1:]]
    if exe.startswith('python') or os.path.abspath(str(args[0])) == os.path.abspath(sys.executable): return _python(rest, out, env, cwd)
    if exe == 'nx_extract': return _nxtools('nx_extract_main', rest, out)
    if exe == 'dmsh_xlate': return _nxtools('dmsh_xlate_main', rest, out)
    if exe == 'spirv-cross': return _spirv_cross(rest, out)
    if exe == 'xcrun': return _xcrun(rest, out, stdin, cwd)
    if exe in ('metal', 'metallib'): return _metal(exe, rest, out, stdin, cwd)
    if exe == 'sysctl': return _sysctl(rest, out)
    if exe == 'xcode-select': out.write('/nxnativeios/xcode\n'); return 0
    if exe == 'zstd': return _zstd(rest, out_bin, stdin)
    if exe == 'dmhost_oodle':   # the Mac host's decoder step (oodle.py); booting the game itself is not possible here
        from . import oodle
        if env and env.get('DM_OODLE_JOB'): return oodle.run_job(env['DM_OODLE_JOB'], log=lambda l: out.write(l + '\n'))
        out.write('[RED] nxnativeios: this step runs the game itself in nxnative\'s Mac host (to capture the shaders it makes while it runs), which a phone cannot do\n'); return 127
    if exe == 'bash' and rest and rest[0].endswith('build_ipa.sh'): return _build_ipa(rest[1:], out, env)
    out.write(f'[RED] nxnativeios: "{exe}" cannot run on the phone ({" ".join(map(str, args))[:200]})\n')
    return 127


def _build_ipa(args, out, env):
    """build_ipa.sh <out.ipa>: assemble.py puts the IPA together from the shell (no xcodebuild on the phone)"""
    if not args or args[0].startswith('--'): out.write('[RED] nxnativeios: only "build_ipa.sh <out.ipa>" runs on the phone (no Xcode project)\n'); return 2
    from . import assemble
    saved = dict(os.environ)
    try:
        if env is not None: os.environ.clear(); os.environ.update(env)
        assemble.assemble(__import__('pathlib').Path(args[0]), log=lambda l: out.write(l + '\n'))
        return 0
    except assemble.AssembleError as e: out.write(f'[RED] {e}\n'); return 1
    finally: _set_environ(saved)


class InProcess:
    """subprocess.Popen's interface; the command runs in this process: at construction, or at communicate() when it reads stdin."""
    def __new__(cls, args=None, *a, **kw):
        # the Mac host as a request / answer pipe (DM_OODLE_SERVE): a conversation, not a command that runs once
        env = kw.get('env')
        if isinstance(args, (list, tuple)) and args and os.path.basename(str(args[0])) == 'dmhost_oodle' and env and env.get('DM_OODLE_SERVE'):
            from . import oodle
            return oodle.Process(args, stderr=kw.get('stderr'), log=LOG)
        return object.__new__(cls)

    def __init__(self, args, bufsize=-1, executable=None, stdin=None, stdout=None, stderr=None, preexec_fn=None, close_fds=True, shell=False,
                 cwd=None, env=None, universal_newlines=None, startupinfo=None, creationflags=0, restore_signals=True, start_new_session=False,
                 pass_fds=(), *, user=None, group=None, extra_groups=None, encoding=None, errors=None, text=None, umask=-1, pipesize=-1, process_group=None):
        if shell or isinstance(args, (str, bytes)): args = ['/bin/sh', '-c', args] if shell else [args]
        self.args = list(args); self.pid = 2147483000; self.returncode = None   # a pid nothing has: a group signal sent to it finds no process, never this app
        self._text = bool(text or universal_newlines or encoding or errors)
        self._enc, self._err = encoding or 'utf-8', errors or 'strict'
        self._spec = (stdin, stdout, stderr); self._env = env; self._cwd = os.fspath(cwd) if cwd else None
        self.stdin = io.BytesIO() if stdin == PIPE else None
        self.stdout = self.stderr = None
        self._out = self._errout = None
        if stdin != PIPE: self._run(None)

    def _run(self, data):
        stdin, stdout, stderr = self._spec
        if data is None and stdin not in (None, PIPE, DEVNULL):   # a file
            f = stdin if hasattr(stdin, 'read') else open(stdin, 'rb', closefd=False)
            data = f.read()
        if isinstance(data, str): data = data.encode(self._enc)
        out, bin_ = _Sink(), io.BytesIO()
        try: self.returncode = _dispatch(self.args, out, bin_, data, self._env, self._cwd)
        except Exception as e: out.write(f'[RED] nxnativeios: {self.args[0]}: {e!r}\n'); self.returncode = 1
        payload = bin_.getvalue() + out.value().encode('utf-8', 'replace')
        self._deliver(payload, stdout, 'stdout')
        if os.path.basename(str(self.args[0])).startswith('python'): _mark(f'[py] output handed back ({len(payload) // 1024:,} KB)')
        if stderr not in (None, STDOUT, DEVNULL, PIPE): pass   # everything went to stdout's payload; a separate stderr file gets nothing
        if stderr == PIPE: self.stderr = self._wrap(b''); self._errout = b''

    def _wrap(self, b):
        return io.StringIO(b.decode(self._enc, self._err)) if self._text else io.BytesIO(b)

    def _deliver(self, payload, target, name):
        if target == PIPE:
            self._out = payload; self.stdout = self._wrap(payload)
        elif target in (None, DEVNULL):
            if target is None and LOG is None: sys.stdout.write(payload.decode('utf-8', 'replace'))
        elif isinstance(target, int):
            os.write(target, payload)
        else:
            try: target.write(payload if 'b' in getattr(target, 'mode', 'b') else payload.decode('utf-8', 'replace'))
            except TypeError: target.write(payload.decode('utf-8', 'replace'))
            with contextlib.suppress(Exception): target.flush()

    def communicate(self, input=None, timeout=None):
        if self.returncode is None:
            if input is None and self.stdin is not None: input = self.stdin.getvalue()
            self._run(input)
        conv = lambda b: None if b is None else (b.decode(self._enc, self._err) if self._text else b)
        return conv(self._out), conv(self._errout)

    def wait(self, timeout=None):
        if self.returncode is None: self.communicate()
        return self.returncode
    def poll(self): return self.returncode
    def kill(self): pass
    terminate = kill
    def send_signal(self, sig): pass
    def __enter__(self): return self
    def __exit__(self, *exc):
        for s in (self.stdout, self.stderr, self.stdin):
            if s: s.close()
        if self.returncode is None: self.wait()


class ThreadPool:
    """multiprocessing.Pool's interface on concurrent.futures threads: no fork, no semaphores, no pipes."""
    def __init__(self, processes=None, initializer=None, initargs=(), maxtasksperchild=None, context=None):
        import concurrent.futures as cf
        self._ex = cf.ThreadPoolExecutor(processes or os.cpu_count() or 1, initializer=initializer, initargs=initargs)
    def map(self, fn, it, chunksize=None): return list(self._ex.map(fn, it))
    def starmap(self, fn, it, chunksize=None): return list(self._ex.map(lambda a: fn(*a), it))
    def imap(self, fn, it, chunksize=1): return self._ex.map(fn, it)
    def imap_unordered(self, fn, it, chunksize=1):
        import concurrent.futures as cf
        for f in cf.as_completed([self._ex.submit(fn, x) for x in it]): yield f.result()
    def apply(self, fn, args=(), kwds={}): return fn(*args, **kwds)
    def apply_async(self, fn, args=(), kwds={}, callback=None, error_callback=None):
        f = self._ex.submit(fn, *args, **kwds)
        class R:
            def get(self, timeout=None): return f.result(timeout)
            def wait(self, timeout=None): f.exception(timeout)
            def ready(self): return f.done()
            def successful(self): return f.done() and f.exception() is None
        if callback or error_callback:
            def done(x):
                e = x.exception()
                if e is None and callback: callback(x.result())
                elif e is not None and error_callback: error_callback(e)
            f.add_done_callback(done)
        return R()
    def map_async(self, fn, it, chunksize=None, callback=None, error_callback=None):
        return self.apply_async(lambda: self.map(fn, it), callback=callback, error_callback=error_callback)
    def starmap_async(self, fn, it, chunksize=None, callback=None, error_callback=None):
        return self.apply_async(lambda: self.starmap(fn, it), callback=callback, error_callback=error_callback)
    def close(self): pass
    def join(self): self._ex.shutdown(wait=True)
    def terminate(self): self._ex.shutdown(wait=False, cancel_futures=True)
    def __enter__(self): return self
    def __exit__(self, *e): self.terminate() if e[0] else self.join()


def _avail():
    """the bytes iOS says this app can still allocate (os_proc_available_memory), None where there is no such call"""
    try:
        f = ctypes.CDLL(None).os_proc_available_memory; f.restype = ctypes.c_size_t
        return f()
    except Exception: return None


def _size(path):
    """a file's size: the game's files are often inside RomFS.img, where only upstream's romfs.stat can see them (os.path.getsize raised and every task weighed 0, so nothing was gated)"""
    try: return os.path.getsize(path)
    except OSError: pass
    try:
        import romfs
        return romfs.stat(path).st_size
    except Exception: return 0


def _weight(args):
    """what a pooled task is expected to hold in memory: the jobs it names (a path, its name, and for a range of an archive more) -> bytes. A whole file is read and decoded in one go
    (about three times its size); a range of a big archive holds a fraction"""
    w = 0
    def walk(x, depth=0):
        nonlocal w
        if isinstance(x, (list, tuple)) and depth < 3:
            if x and isinstance(x[0], str) and len(x[0]) > 1 and x[0][0] == '/' and len(x) >= 2:
                s = _size(x[0])
                w += 3 * s if len(x) <= 2 else min(3 * s, 512 << 20)
            else:
                for y in x: walk(y, depth + 1)
    walk(args)
    return w


class _GatedExecutor:
    """concurrent.futures.ProcessPoolExecutor for the phone: threads in this process, so every worker's memory is the app's. nxnative sizes its pool to the CPUs and lets each worker read
    whole game files; on a Mac that is fine, here six workers on gigabyte files run the app out of memory (iOS kills it). A task starts when the app has room for what it names (weighed by
    _weight) and for a margin; the first one always starts, and one that waited two minutes starts anyway (a task that waits for its own children must not hang)."""
    BUDGET, LOW = 3500 << 20, 2400 << 20
    def __init__(self, max_workers=None, initializer=None, initargs=()):
        import concurrent.futures as cf
        self._ex = cf.ThreadPoolExecutor(max_workers, initializer=initializer, initargs=initargs)
        self._c, self._running, self._held = threading.Condition(), 0, 0
    def _run(self, fn, a, k):
        w = min(_weight(a), self.BUDGET)
        t0 = time.monotonic()
        with self._c:
            while self._running and time.monotonic() - t0 < 120:
                free = _avail()
                if self._held + w <= self.BUDGET and (free is None or free - w > self.LOW): break
                self._c.wait(0.5)
            self._running += 1; self._held += w
        if w > (700 << 20) and LOG: LOG(f'[memory] a task of about {w >> 20} MB starts ({self._running} running)')
        try: return fn(*a, **k)
        finally:
            with self._c: self._running -= 1; self._held -= w; self._c.notify_all()
    def submit(self, fn, /, *a, **k): return self._ex.submit(self._run, fn, a, k)
    def map(self, fn, *its, timeout=None, chunksize=1):
        fs = [self.submit(fn, *x) for x in zip(*its)]
        def gen():
            for f in fs: yield f.result(timeout)
        return gen()
    def shutdown(self, wait=True, *, cancel_futures=False): self._ex.shutdown(wait=wait, cancel_futures=cancel_futures)
    def __enter__(self): return self
    def __exit__(self, *e): self.shutdown(wait=True); return False


class _Context:
    """multiprocessing.get_context('fork') and friends: the real context, with Pool replaced"""
    def __init__(self, real): self._real = real
    def __getattr__(self, name): return getattr(self._real, name)
    Pool = ThreadPool
    def get_start_method(self, allow_none=False): return 'thread'


def install(log=None):
    """Make every subprocess and multiprocessing pool of this interpreter run in it."""
    global LOG
    LOG = log
    subprocess.Popen = InProcess
    import multiprocessing, concurrent.futures as cf
    real_ctx = multiprocessing.get_context
    multiprocessing.Pool = ThreadPool
    multiprocessing.get_context = lambda method=None: _Context(real_ctx(None))
    cf.ProcessPoolExecutor = lambda max_workers=None, mp_context=None, initializer=None, initargs=(), **k: _GatedExecutor(max_workers, initializer, initargs)
    os.environ.setdefault('DM_REWRITE_J', '1')     # patch_nso.py: no worker processes
    os.environ.setdefault('DMSH_PROCS', '0')       # dmsh_build.py: threads, not processes
    os.environ.setdefault('DMSH_PCH', '0')         # no precompiled Metal header: there is no Metal compiler
    os.environ.setdefault('DM_ALLOW_OTHER_METAL', '1')   # the lock's compiler cannot be on the phone (docs/DESIGN.md)
    _patch_on_import('dmsh_side', _side_patch)
    _patch_on_import('tool_lock', _lock_patch)
    _patch_on_import('proc_group', _group_patch)
    _guard_kill()


def _guard_kill():
    """In the phone's one process, a "process group of the command" is this app's own: killpg / kill with pid 0, 1 or this process's own group or pid would end the app (iOS then reports nothing).
    nxnative's proc_group stops a group with them after each tool run. Such a signal is dropped and written to the log."""
    real_killpg, real_kill = os.killpg, os.kill
    def killpg(pgid, sig):
        if pgid <= 1 or pgid in (os.getpgrp(), os.getpid()):
            _mark(f'[guard] os.killpg({pgid}, {sig}) dropped'); return
        return real_killpg(pgid, sig)
    def kill(pid, sig):
        if sig != 0 and (pid <= 1 or pid == os.getpid()):
            _mark(f'[guard] os.kill({pid}, {sig}) dropped'); return
        return real_kill(pid, sig)
    os.killpg, os.kill = killpg, kill


def _group_patch(m):
    """proc_group.Group runs a command in a process group of its own and reads its output from a pipe by file descriptor. Here the command has already run in this process (InProcess):
    its output is in memory, and there is no group to stop."""
    class Group:
        def __init__(self, cmd, grace=None, drain=None, **popen):
            self.grace, self.drain = 5.0 if grace is None else grace, 5.0 if drain is None else drain
            self.paused, self.stragglers, self.done = False, [], False
            self.p = subprocess.Popen([str(c) for c in cmd], **{k: v for k, v in popen.items() if k != 'start_new_session'})
            self.pgid = self.p.pid
        def __enter__(self): return self
        def __exit__(self, kind, exc, tb):
            if self.p.stdout: self.p.stdout.close()
            return False
        def pause(self): pass
        def resume(self): pass
        def stop(self, sig=None): self.done = True
        def finish(self): self.p.wait(); self.done = True; return self.p.returncode
        def lines(self):
            out = self.p.stdout
            if out is None: return
            for ln in out:
                yield ln.decode('utf-8', 'replace') if isinstance(ln, bytes) else ln
    m.Group = Group
    m.members = lambda pgid: []


def _lock_patch(m):
    """tool_lock.tools_now fingerprints the committed macOS executables of the translator and SPIRV-Cross. The phone runs NxTools.framework and SpirvCross.framework instead,
    built from the same pinned sources (CI: dmsh_xlate's embedded source digest equals the in-repo one, SpirvCross gives the pinned binary's MSL byte for byte), so those two
    report the lock's values. The translator's embedded source digest is still asked of the real tool; the Metal compilers report what runs here (METAL_VERSION), which only
    DM_ALLOW_OTHER_METAL lets through."""
    real = m.tools_now
    def tools_now():
        want = dict(l.rstrip('\n').split('\t', 1) for l in open(m.LOCK) if '\t' in l and not l.startswith('#'))
        t = dict(want)
        t['xlate_source'] = m.xlate_embedded()
        for sdk in ('macosx', 'iphoneos'): t['metal_' + sdk] = METAL_VERSION
        return t
    m.tools_now = tools_now


def _side_patch(m):
    """dmsh_side.cut parses a compiled metallib. A library here is MSL source: each piece is the whole source (the host finds each entry point by name)."""
    real = m.cut
    def cut(lib, *groups):
        if lib[:4] == b'MTLB': return real(lib, *groups)
        return tuple(lib for _ in range(len(groups) + 1))
    m.cut = cut


def _patch_on_import(name, fn):
    import importlib.abc, importlib.machinery
    if name in sys.modules: fn(sys.modules[name]); return
    class Hook(importlib.abc.MetaPathFinder):
        def find_spec(self, fullname, path, target=None):
            if fullname != name: return None
            sys.meta_path.remove(self)
            spec = importlib.machinery.PathFinder.find_spec(fullname, path)
            if spec and spec.loader:
                real_exec = spec.loader.exec_module
                def exec_module(module): real_exec(module); fn(module)
                spec.loader.exec_module = exec_module
            return spec
    sys.meta_path.insert(0, Hook())
