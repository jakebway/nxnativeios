"""nxnativeios: what the builder app calls (PythonBridge.m nxb_python_build). One job folder per build:

  <job>/job.json      {"inputs": [file paths], "ipas": "<IPAs folder>", "shells": "<bundled shells folder>",
                       "upstream_zip": "<bundled nxnative.zip>", "upstream": "<writable folder for it>", "options": {...}}
  <job>/log.txt       every line of the build, as it comes (the app shows it)
  <job>/status.json   {"state": "running"|"done"|"failed", "stage": ..., "progress": 0..1, "ipa": ..., "error": ...}

Inputs are .zip files and/or single files (no folder picker): keys are the file named prod.keys (else the one *.keys file), the game
is every .nsp/.xci/.nsz/.xcz (base game, update, DLC), or one .nup file (needs no keys).
"""
import threading, io, json, math, os, re, shutil, subprocess, sys, time, traceback, zipfile
from pathlib import Path

GAME_EXT = ('.nsp', '.xci', '.nsz', '.xcz', '.nup')   # .nup: a Switch 2 game in one NUP container (base, updates, DLC); it needs no keys


class Joined(io.RawIOBase):
    """Several files read as one: the parts of a split zip (game.zip.001, .002, ... or game.z01, game.z02, ..., game.zip)."""
    def __init__(self, paths):
        self.f = [open(p, 'rb') for p in paths]
        self.sizes = [os.path.getsize(p) for p in paths]
        self.starts = [sum(self.sizes[:i]) for i in range(len(paths))]
        self.total = sum(self.sizes); self.pos = 0
    def readable(self): return True
    def seekable(self): return True
    def tell(self): return self.pos
    def seek(self, off, whence=0):
        self.pos = off if whence == 0 else self.pos + off if whence == 1 else self.total + off
        self.pos = max(0, self.pos); return self.pos
    def readinto(self, b):
        n = 0; mv = memoryview(b)
        while n < len(b) and self.pos < self.total:
            i = max(j for j in range(len(self.f)) if self.starts[j] <= self.pos)
            self.f[i].seek(self.pos - self.starts[i])
            got = self.f[i].readinto(mv[n:n + min(len(b) - n, self.starts[i] + self.sizes[i] - self.pos)])
            if not got: break
            n += got; self.pos += got
        return n
    def close(self):
        for f in self.f: f.close()
        super().close()


def split_groups(inputs):
    """([(group name, [part paths in order])], [other inputs]): game.zip.001/.002/..., or game.z01/game.z02/... with game.zip last."""
    parts, rest = {}, []
    for p in map(Path, inputs):
        m = re.fullmatch(r'(.+)\.zip\.(\d{3})', p.name, re.I) or re.fullmatch(r'(.+)\.z(\d{2})', p.name, re.I)
        if m: parts.setdefault((p.parent, m.group(1)), []).append((int(m.group(2)), p))
        else: rest.append(p)
    groups = []
    for (d, name), lst in parts.items():
        lst.sort(key=lambda t: t[0]); paths = [p for _, p in lst]
        last = next((q for q in rest if q.parent == d and q.name.lower() == name.lower() + '.zip'), None)
        if last is not None: rest.remove(last); paths.append(last)   # spanned zip: the .zip is the last part
        nums = [n for n, _ in lst]
        if nums != list(range(nums[0], nums[0] + len(nums))) or nums[0] not in (0, 1):
            raise RuntimeError(f'{name}: some parts of the split zip are missing (have {", ".join(p.name for p in paths)})')
        groups.append((name, paths))
    return groups, rest


def open_split_zip(paths):
    """A ZipFile over the parts. A spanned zip (.z01, .z02, .zip) keeps each entry's offset relative to its own part: made absolute here."""
    j = Joined([str(p) for p in paths]); z = zipfile.ZipFile(j)
    if any(zi.volume for zi in z.infolist()):
        last = j.starts[-1]
        for zi in z.infolist():   # zipfile took the last part's start as the base of every offset
            zi.header_offset += j.starts[min(zi.volume, len(paths) - 1)] - last
    return z


DEFAULT_WEIGHTS = {'unpack': 91, 'check': 5, 'rewrite': 90, 'shader split': 303, 'ios shaders': 1900}   # seconds (a real 100 GB game on an iPhone), until the app has timed a build of its own
GUESS = 90                                         # a stage nothing is known about


def stage_key(name):
    """'unpack v131072' -> 'unpack', 'shader split (3 of 7)' -> 'shader split': the stage without its numbers, to compare builds"""
    return re.sub(r'\s+', ' ', re.sub(r'\(?\bv?\d[\w.]*\b\)?|\bof\b', ' ', name or '')).strip().lower()


class Job:
    def __init__(self, d):
        self.dir = Path(d); self.cfg = json.loads((self.dir / 'job.json').read_text())
        self.logf = open(self.dir / 'log.txt', 'a', buffering=1, encoding='utf-8')
        self.story = open(self.dir / 'story.txt', 'a', buffering=1, encoding='utf-8')   # the lines the app shows: the build's own story, small however long the full log grows
        self.status = {'state': 'running', 'stage': 'starting', 'progress': 0.0}
        self.t0 = time.time()
        self.times_file = Path(self.cfg['upstream']).parent / 'stage_times.json'   # how long each stage took in earlier builds
        try: self.hist = json.loads(self.times_file.read_text())
        except (OSError, ValueError): self.hist = {}
        self.hist = {**DEFAULT_WEIGHTS, **self.hist}
        self.phase = None; self._maxp = 0.0
        self.done_stages = {}       # key -> seconds, this build
        self.stage_t0 = None; self.frac = 0.0
        self._last_set = 0.0
        self._lock = threading.RLock()

    _QUIET = ('[', 'progress: ', 'frame step', 'function patch', 'shaders: ', 'main {', 'subsdk0 {', 'sdk {', '  File ', '    File ')

    _TOLD = ('input:', 'keys:', 'game:', 'rar:', 'done:', 'unpacking nxnative', 'Traceback', 'RuntimeError', 'BuildError')

    def _story(self, line):
        """What the app's log shows: the build's own story. A whitelist: a stage can print tens of thousands of other lines (one per shader), which would push the story out of the app's view."""
        if line.startswith('[RED]') or line.startswith(self._TOLD): return True
        if line.startswith('{"ev"'): return any(f'"ev": "{k}"' in line for k in ('say', 'stage', 'step', 'stage_end'))
        return False

    def log(self, line):
        self.logf.write(line.rstrip('\n') + '\n')
        if self._story(line): self.story.write(line.rstrip('\n') + '\n')
        if line.startswith('{"ev"'): self._event(line)
        elif line.startswith('progress: '):
            m = re.match(r'progress: (\d+)/(\d+)\s*$', line)
            if m and int(m.group(2)):
                a, b = int(m.group(1)), int(m.group(2)); self.frac = min(1.0, a / b)
                el = time.time() - (self.stage_t0 or time.time())
                self.status.update(detail=f'{a:,} of {b:,}', eta=(el * (1 - self.frac) / self.frac) if self.frac > 0.02 else None)
                self.set(progress=self._overall())

    def _event(self, line):   # the NSP script's --progress json events
        try: ev = json.loads(line)
        except ValueError: return
        try: self._event2(ev)
        except Exception: pass   # a progress event must never stop a build

    def _weight(self, key):
        return float(self.hist.get(key) or GUESS)

    def _overall(self):
        """Fraction of the whole build: stages are weighted by how long they took before (the first build guesses), the running stage by its own progress."""
        st = self.status; n = st.get('n') or 1; key = st.get('key') or ''
        done = sum(self.done_stages.values()) if False else sum(self._weight(k) for k in self.done_stages)
        cur = self._weight(key) if key else 0.0
        left = max(0, n - len(self.done_stages) - (1 if key else 0))
        known = [self._weight(k) for k in self.hist if k] or [GUESS]
        total = done + cur + left * (sum(known) / len(known))
        frac = min(self.frac, 1.0)
        if key == 'ios shaders': frac = frac * 0.80   # the compile counter is the first 80 % of the stage; the checks after it have no counter
        if self.phase:   # a step with no counter: creeps toward the end of its share of the stage, never reaching it
            t0, base, span, tau = self.phase; frac = base + span * (1 - math.exp(-(time.time() - t0) / tau))
        p = min(0.995, (done + cur * frac) / total) if total else 0.0
        self._maxp = max(self._maxp, p)   # never backwards: the stage count grows as the script announces stages
        return self._maxp

    def _event2(self, ev):
        kind = ev.get('ev'); k, n = ev.get('k'), ev.get('n') or self.status.get('n')
        if kind == 'stage':
            try: from . import cleanup; self.log(f'[disk] {cleanup.free_gb(self.dir):.1f} GB free')
            except Exception: pass
        if kind == 'stage' and stage_key(ev.get('name')) == 'rewrite' and not getattr(self, 'keep_game', False):   # a game of several programs (Super Mario 3D All-Stars) builds each program from the same folder
            self.free('input/game', 'the game file copy (its contents are unpacked)')
        if kind == 'stage_end' and stage_key(ev.get('name')).startswith('ios shaders'):
            for d in (self.dir / 'build').glob('*/shader/pkg*'): self.free(d, 'the shader package')
        if kind == 'stage':
            key = stage_key(ev.get('name')); self.phase = None; self.frac = 0.0; self.stage_t0 = time.time(); self.stage_total = None
            self.status.update(stage=ev.get('name') or self.status['stage'], key=key, k=k, n=n, step='', detail='', eta=None)
            self.set(progress=self._overall())
        elif kind == 'step':
            st = ev.get('step') or ''
            if 'shader memory reads' in st: self.phase = (time.time(), 0.80, 0.18, 300.0)     # ~5 min on a phone
            elif 'uniform reads' in st: self.phase = (time.time(), 0.90, 0.09, 1500.0)       # ~15-25 min (a build with the optional table)
            self.set(step=st, detail='', eta=None, progress=self._overall())
        elif kind == 'stage_end':
            key = stage_key(ev.get('name')); self.done_stages[key] = float(ev.get('elapsed') or 0); self.frac = 1.0
            self.status['key'] = ''; self.phase = None; self.finish_times()   # timed as it goes: a build that stops still teaches the next one
            self.set(progress=self._overall(), detail='', eta=None)
        elif kind == 'progress':
            done, total = ev.get('done'), ev.get('total')
            if total: self.stage_total = (total, ev.get('unit') or '')   # an estimate from the stage's first event, kept for the ones that omit it
            elif done is not None and getattr(self, 'stage_total', None) and done <= self.stage_total[0] * 1.5:
                total = self.stage_total[0]; ev = dict(ev, unit=self.stage_total[1])
            frac = ev.get('frac')
            if frac is None and total and done is not None: frac = min(done / total, 0.99)
            if frac is not None: self.frac = frac
            unit = ev.get('unit') or ''
            detail = (f'{done:,} / {total:,} {unit}' if total and done is not None else f'{done:,} {unit}' if done is not None else '').strip()
            if unit == 'B' and done is not None: detail = f'{done / 1e9:.1f} / {total / 1e9:.1f} GB' if total else f'{done / 1e9:.1f} GB'
            eta = ev.get('eta')
            if eta is None and frac and frac > 0.02 and self.stage_t0: eta = (time.time() - self.stage_t0) * (1 - frac) / frac
            if time.time() - self._last_set >= 1.0:   # the app polls once a second
                self._last_set = time.time()
                self.set(progress=self._overall(), detail=detail, eta=eta, step=ev.get('step') or self.status.get('step', ''))

    def free(self, what, note):
        """Disk space back as soon as nothing needs a file any more: a big game takes 100 GB of work files if they all stay until the end."""
        try:
            p = self.dir / what if isinstance(what, str) else what
            own = lambda f: f.stat().st_nlink == 1   # a second name for a file that stays (the picked copy in Imports/) gives nothing back
            n = sum(f.stat().st_size for f in p.rglob('*') if f.is_file() and own(f)) if p.is_dir() else (p.stat().st_size if p.exists() and own(p) else 0)
            shutil.rmtree(p, ignore_errors=True) if p.is_dir() else p.unlink(missing_ok=True)
            if n: self.log(f'[cleanup] freed {n / 1e9:.1f} GB: {note}')
        except Exception: pass

    def finish_times(self):
        """Remember how long each stage took, for the next build's progress bar."""
        try:
            h = dict(self.hist)
            for k, v in self.done_stages.items():
                if v > 0: h[k] = round(v, 1)
            self.times_file.write_text(json.dumps(h))
        except OSError: pass

    def set(self, **kw):
        """status.json for the app: written under a lock (the heartbeat thread and the build both write), and a failed write never reaches the build."""
        with self._lock:
            self.status.update(kw); self.status['elapsed'] = round(time.time() - self.t0)
            try:
                tmp = self.dir / 'status.json.tmp'; tmp.write_text(json.dumps(self.status)); os.replace(tmp, self.dir / 'status.json')
            except OSError: pass


_KEEP = []

def _trace_exits(job):
    """A build that ends without any error was ended by something calling exit, or by the system. Log who calls exit, and where the build is, so the last lines say."""
    import ctypes, traceback
    me = threading.get_ident()
    def stamp(tag):
        try:
            for tid, fr in sys._current_frames().items():
                job.logf.write(f'[where] {tag}: thread {tid}\n' + ''.join(traceback.format_stack(fr)[-5:])); job.logf.flush()
        except Exception: pass
    real_exit = os._exit
    def _exit(code=0): stamp(f'os._exit({code})'); real_exit(code)
    os._exit = _exit
    try:
        cb = ctypes.CFUNCTYPE(None)(lambda: stamp('C exit() called')); _KEEP.append(cb)
        ctypes.CDLL(None).atexit(cb)
    except Exception: pass
    def loop():   # where the build is, with the time: on every change of position and at least every 10 s, for the whole build, so the last line dates the end
        last, t = None, 0.0
        try: f = ctypes.CDLL(None).os_proc_available_memory; f.restype = ctypes.c_size_t
        except (OSError, AttributeError): f = None
        while True:
            from . import shim as _shim
            time.sleep(0.05 if time.time() < _shim.FAST_UNTIL else 0.5)
            try:
                fr = sys._current_frames().get(me)
                pos = 'build thread gone' if fr is None else ' < '.join(f'{Path(x.filename).name}:{x.lineno} {x.name}' for x in reversed(traceback.extract_stack(fr)[-3:]))
                if pos != last or time.time() - t >= 10:
                    job.logf.write(f'[where {time.strftime("%H:%M:%S")}] {pos}' + (f' | {f() / 1e6:,.0f} MB free' if f else '') + f' | {threading.active_count()} threads\n'); job.logf.flush()
                    last, t = pos, time.time()
            except Exception: pass
    threading.Thread(target=loop, daemon=True).start()


def watch_memory(job):
    """A line in the log when the phone's free memory for this app changes much: an app that is closed for memory leaves no error, only this."""
    import ctypes, resource, threading
    try:
        f = ctypes.CDLL(None).os_proc_available_memory; f.restype = ctypes.c_size_t
    except (OSError, AttributeError): return
    def loop():
        last = None; t = 0
        while True:
            try:
                free = f() / 1e6; peak = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1e6
                if last is None or abs(free - last) > 250 or time.time() - t > (10 if free < 1500 else 120):
                    job.log(f'[memory] {free:,.0f} MB free for this app, peak {peak:,.0f} MB'); last = free; t = time.time()
            except Exception: pass
            time.sleep(5)
    threading.Thread(target=loop, daemon=True).start()
    def beat():   # status.json is also rewritten once a second, so the phone's clock and estimate never freeze between events
        while True:
            time.sleep(1)
            try: job.set()
            except Exception: pass
    threading.Thread(target=beat, daemon=True).start()


def unknown_game(job, c, driver, game_dir, keys, tid):
    from . import cleanup
    """A game upstream has no profile for: survey it and write the provisional profile, and keep both (they are small) in the IPAs folder to send for a real profile."""
    job.log(f'[RED] {tid} has no profile yet: surveying the game and saving what a profile is made from')
    job.set(stage='surveying the game')
    pdir = job.dir / 'profile'
    try:
        driver.build(game_dir, keys, None, job.dir, log=job.log, extra=['--profile-out', str(pdir)], profile_only=True)
    except driver.ProfileDone:
        pass
    out = Path(c['ipas']) / f'{tid} profile'
    shutil.rmtree(out, ignore_errors=True); out.mkdir(parents=True, exist_ok=True)
    n = 0
    for src in list(Path(game_dir).glob('*_survey/survey.md')) + list(pdir.rglob('*')):
        if src.is_file() and src.stat().st_size < 5_000_000:
            rel = src.name if src.name == 'survey.md' else src.relative_to(pdir)
            dst = out / rel; dst.parent.mkdir(parents=True, exist_ok=True); shutil.copy2(src, dst); n += 1
    if not n: raise RuntimeError(f'nxnative has no profile for this game ({tid}) and the survey could not be saved: see the log')
    cleanup.free_work(job.dir, job.log, 'the survey files')
    job.log(f'saved {n} files to IPAs/{out.name}')
    job.set(state='failed', stage='needs a profile', error=f'This game ({tid}) has no profile yet, so no IPA can be built. What a profile is made from is saved in the IPAs folder: "{out.name}". Send that folder to be turned into a profile.')
    return 0


def watch_disk(job, floor_gb=3.0):
    """The disk, watched while a build runs: a line every two minutes with the job's biggest folders (a log that says where the space went), and a stop before the disk is full: the work
    files are given back, the build is marked failed with a plain message, and the build thread is interrupted (the app is killed if it does not stop within a minute, which is better than
    a full phone)."""
    import threading, _thread, ctypes
    from . import cleanup
    main_id = threading.get_ident()
    def stop(msg):
        job.log(f'[RED] {msg}')
        try: cleanup.after_failure(job.dir, job.log)
        except Exception: pass
        job.set(state='failed', error=msg)
        try: ctypes.pythonapi.PyThreadState_SetAsyncExc(ctypes.c_ulong(main_id), ctypes.py_object(KeyboardInterrupt))
        except Exception: pass
        time.sleep(60); os._exit(3)
    def loop():
        t = 0; start = cleanup.free_gb(job.dir)
        while True:
            try:
                free = cleanup.free_gb(job.dir)
                job.set(free_gb=round(free, 1), used_gb=round(max(0.0, start - free), 1))   # the app shows both while it builds
                if time.time() - t >= 120 or free < 10:
                    t = time.time()
                    top = ', '.join(f'{n} {b / 1e9:.1f} GB' for n, b in cleanup.breakdown(job.dir)[:5] if b > 5e7)
                    job.log(f'[disk] {free:.1f} GB free; job folder: {top or "small"}')
                if free < floor_gb:
                    stop(f'The phone is out of storage ({free:.1f} GB free): the build was stopped and its work files were cleared. Free some space in Settings > General > iPhone Storage and build again.')
            except Exception: pass
            time.sleep(5)
    threading.Thread(target=loop, daemon=True).start()


def ensure_upstream(zip_path, dest, log):
    """nxnative's scripts and profiles, unpacked once into a writable folder (the script writes into the profiles; the app bundle is read-only)."""
    dest = Path(dest); stamp = dest / '.nxb_stamp'
    want = f'{os.path.getsize(zip_path)}:{int(os.path.getmtime(zip_path))}'
    if stamp.is_file() and stamp.read_text() == want: return dest
    log('unpacking nxnative (first launch after an install or update)')
    tmp = dest.with_name(dest.name + '.tmp'); shutil.rmtree(tmp, ignore_errors=True)
    with zipfile.ZipFile(zip_path) as z: z.extractall(tmp)
    shutil.rmtree(dest, ignore_errors=True); os.replace(tmp, dest); stamp.write_text(want)
    return dest


def gather(job, inputs):
    """Keys and game files from the picked .zip files and single files, into <job>/input/{keys,game}."""
    keys_dir, game_dir = job.dir / 'input/keys', job.dir / 'input/game'
    for d in (keys_dir, game_dir): d.mkdir(parents=True, exist_ok=True)
    def take(name, opener, link=None):
        base = os.path.basename(name)
        if base.startswith('._') or base.startswith('.'): return
        low = base.lower()
        dst = keys_dir / base if low.endswith('.keys') else game_dir / base if low.endswith(GAME_EXT) else None
        if dst is None: return
        done = False
        if link is not None:   # a plain file the app itself holds (Imports/): a second name for the same bytes, not a second 7 GB and a minute of copying
            try: dst.unlink(missing_ok=True); os.link(link, dst); done = True
            except OSError: done = False
        if not done:
            with opener() as src, open(dst, 'wb') as out: shutil.copyfileobj(src, out, 8 << 20)
        job.log(f'input: {base} ({dst.stat().st_size / 1e6:.0f} MB)')
    from . import rar
    rars, inputs = rar.first_volumes(inputs)
    for arc in rars:
        job.log(f'rar: {arc.name}')
        seen = []
        def want(name):
            seen.append(name)
            base = os.path.basename(name); low = base.lower()
            if base.startswith('.'): return None
            if low.endswith('.keys'): return str(keys_dir / base)
            if low.endswith(GAME_EXT): return str(game_dir / base)
            return None
        got = 0
        for name, dst in rar.extract(arc, want): got += 1; job.log(f'input: {os.path.basename(dst)} ({os.path.getsize(dst) / 1e6:.0f} MB)')
        if not got:   # say what the archive holds, so a nested archive or an odd name can be seen
            job.log(f'rar: {arc.name} holds {len(seen)} entries, none a .keys or game file: ' + '; '.join(seen[:8]))
            raise RuntimeError(f'{arc.name} holds no game file or keys. Inside it: ' + (', '.join(os.path.basename(n) for n in seen[:5]) or 'nothing the app could read') + ('…' if len(seen) > 5 else ''))
    groups, inputs = split_groups(inputs)
    for name, paths in groups:
        job.log(f'split zip: {name} ({len(paths)} parts)')
        with open_split_zip(paths) as z:
            for zi in z.infolist():
                if not zi.is_dir(): take(zi.filename, lambda zi=zi: z.open(zi))
    for p in inputs:
        p = Path(p)
        if p.suffix.lower() == '.zip':
            with zipfile.ZipFile(p) as z:
                for zi in z.infolist():
                    if not zi.is_dir(): take(zi.filename, lambda zi=zi: z.open(zi))
        else: take(str(p), lambda p=p: open(p, 'rb'), link=p)
    keys = sorted(keys_dir.glob('*.keys'), key=lambda k: (k.name.lower() != 'prod.keys', k.name))
    if not keys and any(f.suffix.lower() == '.nup' for f in game_dir.iterdir()):
        if not any(game_dir.iterdir()): raise RuntimeError('no game file among the files')
        return None, game_dir   # a NUP carries no encryption: no keys
    if not keys: raise RuntimeError('no prod.keys among the files (a .keys file, alone or inside a .zip)')
    if not any(game_dir.iterdir()): raise RuntimeError('no game file among the files (.nsp, .xci, .nsz or .xcz, alone or inside a .zip)')
    if len(keys) > 1:   # prod.keys + title.keys (same "name = hex" lines): one combined file, prod.keys first
        merged = keys_dir / 'combined.keys'
        with open(merged, 'wb') as out:
            for k in keys:
                out.write(k.read_bytes().rstrip() + b'\n')
        job.log(f'keys: {" + ".join(k.name for k in keys)}')
        return merged, game_dir
    return keys[0], game_dir


def base_title(keys, game_dir, log):
    """The base game's title ID, by nx_extract --contents (the NSP script reads the same lines)"""
    from . import shim
    nups = [f for f in sorted(game_dir.iterdir()) if f.suffix.lower() == '.nup']
    if nups:   # a Switch 2 game: the NUP names its own title ID
        sys.path.insert(0, os.path.join(os.environ['NXB_UPSTREAM'], 'scripts'))
        import pack_nup
        app, *_ = pack_nup.scan(pack_nup.Nup(nups[0]))
        return f'{app:016X}'
    files = [str(f) for f in sorted(game_dir.iterdir()) if f.suffix.lower() in ('.nsp', '.xci')]
    if not files: return None   # NSZ / XCZ: the script converts them first; the shell is checked when the IPA is assembled
    r = subprocess.run(['/nxnativeios/nx_extract', str(keys), '--contents', *files], capture_output=True, text=True)
    tids = [l.split()[2] for l in r.stdout.splitlines() if l.startswith('content Application ')]
    for l in r.stdout.splitlines():
        if l.startswith('[RED]'): log(l)
    return tids[0].upper() if tids else None


def finish_jit(job, c):
    """A game whose program makes code at run time (Super Mario 64 in Super Mario 3D All-Stars) was played on the phone, slowly, with its plugin's code interpreted and every
    request recorded (Documents/recordings/p<N>-<time>, patch 0009). From those recordings: the image (dm/tools/jit_capture.py), NXJit.framework holding it in signed code, and
    its tables in the app (<App>/p<N>/jit), added to the IPA the build made. Installed again over the old app (the saves stay), the program serves its code at full speed."""
    import shutil, zipfile, plistlib
    from . import cleanup
    sys.path[:0] = [str(Path(__file__).resolve().parent), str(Path(__file__).resolve().parent.parent.parent / 'tools')]
    import mkgameframework as mk
    from . import shim
    shim.install(log=job.log)
    repo = Path(os.environ['NXB_UPSTREAM'])
    ipa, rec = Path(c['ipa']), Path(c['recordings'])
    job.set(stage='reading the recordings', progress=0.05)
    if rec.is_file():   # the recordings folder, compressed in Files
        try:
            with zipfile.ZipFile(rec) as z:   # leave out the Mac's resource-fork copies (__MACOSX/, ._name): they hold no recording
                z.extractall(job.dir / 'recordings', [n for n in z.namelist() if not n.startswith('__MACOSX/') and not Path(n).name.startswith('._')])
            rec = job.dir / 'recordings'
        except zipfile.BadZipFile: raise RuntimeError('that file is not a zip. In Files touch and hold the folder named “recordings” and tap Compress, then pick the zip it makes')
        rec.parent.joinpath('recordings.zip').unlink(missing_ok=True)
    real = lambda p: '__MACOSX' not in p.parts and not p.name.startswith('._')
    runs = sorted({p.parent for p in rec.rglob('*.jit') if real(p)})
    vkruns = sorted({p.parent for p in rec.rglob('*.spv') if real(p)})
    if not runs and not vkruns: raise RuntimeError('there are no recordings in that folder. Pick the folder named “recordings” in the game\'s folder (On My iPhone → the game)')
    with zipfile.ZipFile(ipa) as z:
        names = z.namelist(); app = next(n.split('/')[1] for n in names if n.startswith('Payload/') and n.count('/') >= 2)
        meta = json.loads(z.read(f'Payload/{app}/nxshell.json')) if f'Payload/{app}/nxshell.json' in names else {}
    base = int(meta.get('game') or c.get('game') or '0', 16)
    if not base: raise RuntimeError('this IPA does not say which game it is (no nxshell.json): build it again with this version of NXnativeiOS')
    by_tag = {}
    for d in runs: by_tag.setdefault(d.name.split('-')[0], []).append(d)
    secs, extra = [], {}
    for tag, ds in sorted(by_tag.items()):
        if not re.fullmatch(r'p\d+', tag): continue
        prof = f'{base + int(tag[1:]):016X}'
        job.log(f'{tag}: {len(ds)} recording(s): ' + ', '.join(f'{d.name} ({sum(1 for _ in d.glob("*.jit"))} requests)' for d in ds))
        if len(ds) < 2:
            if not vkruns: raise RuntimeError('only one recording: open the game from its menu a second time, wait for its title screen, close it, then try again (two runs tell which words are addresses)')
            job.log(f'{tag}: only one recording, left for later (it needs two)'); continue
        out = job.dir / f'jit-{tag}'; shutil.rmtree(out, ignore_errors=True)
        job.set(stage=f'building the image ({tag})', progress=0.2)
        r = subprocess.run([sys.executable, str(repo / 'dm/tools/jit_capture.py'), '--profile', prof, *map(str, ds), str(out)], capture_output=True, text=True, env=dict(os.environ, DM_GAME=prof))
        for l in (r.stdout + r.stderr).splitlines()[-40:]: job.log(l)
        if r.returncode or not (out / 'jit.img').is_file(): raise RuntimeError(f'the recordings could not be turned into an image (jit_capture.py exit {r.returncode}); send log.txt')
        img = out / 'jit.img'; bl = mk.Blob(); sz = img.stat().st_size; bl.add_file(str(img), sz, 0, mk.r16(sz)); secs.append(('__TEXT', f'__dm{tag}_jit', bl))
        extra[f'Payload/{app}/{tag}/jit/jit.tsv'] = out / 'jit.tsv'; extra[f'Payload/{app}/{tag}/jit/jit.out'] = out / 'jit.out'
    for d in vkruns:   # a program's run-time shaders (patch 0010): its library, in the app at msl/<program>/vkrec, which the player loads beside the one in the game files
        tag = d.name.split('-')[0]
        if not re.fullmatch(r'p\d+', tag): continue
        by_tag.setdefault(tag, [])
        n = sum(1 for _ in d.glob('*.spv')); job.log(f'{tag}: {n} recorded shaders')
        job.set(stage=f'translating {n:,} recorded shaders ({tag})', progress=0.4)
        out = job.dir / f'vk-{tag}'; shutil.rmtree(out, ignore_errors=True); out.mkdir(parents=True)
        r = subprocess.run([sys.executable, str(repo / 'dm/gfx/tools/vk_shaders.py'), str(d), str(out / 'mac'), '--ios', str(out / 'ios')], capture_output=True, text=True, env=dict(os.environ, DM_ALLOW_OTHER_METAL='1'))
        for l in (r.stdout + r.stderr).splitlines()[-20:]: job.log(l)
        lib = out / 'ios/vk'
        if r.returncode or not (lib / 'vk_shaders.metallib').is_file(): raise RuntimeError(f'the recorded shaders could not be translated (vk_shaders.py exit {r.returncode}); send log.txt')
        for f in ('vk_shaders.metallib', 'vk_shaders.tsv'): extra[f'Payload/{app}/msl/{tag}/vkrec/vk/{f}'] = lib / f
    if not secs and not any('/vkrec/' in k for k in extra): raise RuntimeError('no recordings of a program in that folder')
    job.set(stage='making the app', progress=0.6)
    if secs:
        fw = job.dir / 'NXJit.framework'; fw.mkdir(parents=True, exist_ok=True)
        mk.write_dylib(secs, str(fw / 'NXJit'), 'ios', install_name='@rpath/NXJit.framework/NXJit')
        (fw / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier': f'org.nxnative.jit.{base:016x}', 'CFBundleExecutable': 'NXJit', 'CFBundlePackageType': 'FMWK', 'CFBundleName': 'NXJit',
            'CFBundleVersion': '1', 'CFBundleShortVersionString': '1.0', 'MinimumOSVersion': '26.0', 'CFBundleSupportedPlatforms': ['iPhoneOS']}))
        extra[f'Payload/{app}/Frameworks/NXJit.framework/NXJit'] = fw / 'NXJit'; extra[f'Payload/{app}/Frameworks/NXJit.framework/Info.plist'] = fw / 'Info.plist'
    tmp = ipa.with_suffix('.ipa.part')
    with zipfile.ZipFile(ipa) as zin, zipfile.ZipFile(tmp, 'w', allowZip64=True) as zout:
        for zi in zin.infolist():
            if zi.filename in extra or (secs and '/Frameworks/NXJit.framework/' in zi.filename) or any(zi.filename.startswith(f'Payload/{app}/{t}/jit/') for t in by_tag): continue
            with zin.open(zi) as src, zout.open(zi, 'w', force_zip64=zi.file_size > (1 << 30)) as dst: shutil.copyfileobj(src, dst, 8 << 20)
        for arc, src in extra.items():
            zi = zipfile.ZipInfo.from_file(src, arc); zi.compress_type = zipfile.ZIP_STORED if src.stat().st_size > (1 << 20) else zipfile.ZIP_DEFLATED
            with open(src, 'rb') as f, zout.open(zi, 'w', force_zip64=True) as dst: shutil.copyfileobj(f, dst, 8 << 20)
    os.replace(tmp, ipa)
    cleanup.free_work(job.dir, job.log, 'the image\'s work files')
    side = ipa.with_suffix('.jit.json'); names = 'it'
    if side.is_file():
        sj = json.loads(side.read_text())
        for j in sj.get('programs', []):
            if j.get('tag') in by_tag: j['fast'] = True
        side.write_text(json.dumps(sj)); names = ', '.join(j.get('name', j.get('tag')) for j in sj.get('programs', []))
    job.set(state='done', stage='done', progress=1.0, ipa=str(ipa), detail='', eta=None, kind='finish',
            notes=[f'Install this IPA with FlareStore over the one you have (your saves stay). {names} then starts at full speed. If it ever stops at a place it has not been before, send log.txt.'])
    job.log(f'done: {ipa.name} (with the recorded code)')
    return 0


def run(job_dir):
    job = Job(job_dir)
    for k in ('DM_GAMES_DIR', 'DM_GAMES_FIRST'): os.environ.pop(k, None)   # the app's Python lives on between builds: the last build's profile folder (deleted by now) must not stay first in this build's search path
    import signal   # the tools install a SIGTERM handler; off the interpreter's main thread that raises, and there is nothing to terminate here anyway
    _sig = signal.signal
    def _safe_signal(num, handler):
        try: return _sig(num, handler)
        except ValueError: return signal.SIG_DFL
    signal.signal = _safe_signal
    watch_memory(job)
    try:   # a crash in native code leaves no Python error: its message and the Python stacks go to the log instead
        import faulthandler
        faulthandler.enable(file=job.logf, all_threads=True)
        os.dup2(job.logf.fileno(), 2); os.dup2(job.logf.fileno(), 1)
        job.log('[crash log on]')
        _trace_exits(job)
    except Exception as e: job.log(f'[crash log off: {e}]')
    so, se = sys.stdout, sys.stderr
    class W:   # the script's prints and progress events go to the log
        def write(self, s):
            for l in s.splitlines():
                if l.strip(): job.log(l)
            return len(s)
        def flush(self): pass
    sys.stdout = sys.stderr = W()
    try:
        c = job.cfg
        os.environ['NXB_UPSTREAM'] = str(ensure_upstream(c['upstream_zip'], c['upstream'], job.log))
        if c.get('kind') == 'finish_jit': return finish_jit(job, c)
        from . import capfix, shim, driver
        capfix.prepare(job.log)
        shim.install(log=job.log)
        from . import cleanup
        cleanup.sweep_temp(job.log)
        cleanup.purge_old_jobs(job.dir, job.log)
        watch_disk(job)
        cleanup.preflight(c['inputs'], job.dir, job.log)
        job.set(stage='reading your files')
        keys, game_dir = gather(job, c['inputs'])
        tid = base_title(keys, game_dir, job.log)
        shells = Path(c.get('shell_cache') or Path(c['shells']).parent / 'Shells')
        profile_out = None
        if tid:
            job.log(f'game: {tid}')
            from . import shells as sh
            if not sh.supported(tid):
                return unknown_game(job, c, driver, game_dir, keys, tid)
            job.set(stage='getting the player')
            z = sh.get(tid, shells, c['shells'], job.log)
            try: job.keep_game = any(l.startswith('programs\t') for l in (Path(os.environ['NXB_UPSTREAM']) / 'dm/games' / tid / 'game.tsv').read_text().splitlines())
            except OSError: pass
            shells = z.parent
            pp = sh.phone_profile(Path(c.get('shell_cache') or Path(c['shells']).parent / 'Shells').parent, tid)
            if (pp / 'game.tsv').is_file(): profile_out = str(pp.parent)   # a profile made on a phone: the build reuses it as its provisional profile
        os.environ['NXB_SHELLS'] = str(shells)
        extra_profile = ['--profile-out', profile_out] if profile_out else []
        o = c.get('options', {})
        extra = list(extra_profile)
        if o.get('language'): extra += ['--language', o['language']]
        if o.get('fallback_icon') and os.path.isfile(o['fallback_icon']): extra += ['--fallback-icon', o['fallback_icon']]
        if 'show_fps' in o: extra += ['--show-fps' if o['show_fps'] else '--no-show-fps']
        if o.get('small_ipa', True): extra += ['--romfs', 'separate', '--keep-extracted']   # the game files stay out of the IPA (a 36 GB IPA cannot be signed or installed): the app takes romfs.img from its Files folder
        os.environ['NXB_FAST'] = '1' if o.get('fast_build', True) else '0'
        os.environ['NXB_LAUNCHER'] = '0' if o.get('launcher') is False else '1'   # NXnative's start screen (with Play) first, as nxnative builds it
        job.set(stage='building')
        rc = driver.build(game_dir, keys, None, job.dir, log=job.log, extra=extra)
        ipas = sorted(job.dir.glob('*.ipa'), key=lambda p: p.stat().st_mtime)
        if rc != 0 or not ipas:
            reds = [l for l in (job.dir / 'log.txt').read_text(errors='replace').splitlines() if '[RED]' in l]
            raise RuntimeError(reds[-1].split('[RED]', 1)[1].strip().strip('"}') if reds else f'the build stopped (exit code {rc})')
        out = Path(c['ipas']); out.mkdir(parents=True, exist_ok=True)
        dst = out / ipas[-1].name; os.replace(ipas[-1], dst)
        if o.get('small_ipa', True):   # the game's files (assemble.py's handover.tsv: place <TAB> source), named and placed the way the player looks for them in its Documents
            fdir = out / f'{dst.stem} game files'; shutil.rmtree(fdir, ignore_errors=True); fdir.mkdir(parents=True, exist_ok=True)
            ho = job.dir / 'build/ipa/handover.tsv'; moved = []
            for l in (ho.read_text().splitlines() if ho.is_file() else []):
                place, src = l.split('\t', 1); src = Path(src); to = fdir / place
                if not src.exists(): job.log(f'[RED] game files: {place} was not made ({src})'); continue
                to.parent.mkdir(parents=True, exist_ok=True); os.replace(src, to); moved.append(place)
            if not moved: job.log('[RED] the game files were not found: the app will not find them')
            else: job.log(f'game files: {fdir.name}: ' + ', '.join(moved) + f' ({cleanup._size(fdir) / 1e9:.1f} GB)')
        if not o.get('keep_build'): shutil.rmtree(job.dir / 'build', ignore_errors=True); shutil.rmtree(job.dir / 'input', ignore_errors=True)
        if not o.get('keep_build'): cleanup.free_work(job.dir, job.log, 'the build\'s work files')
        job.finish_times()
        notes, jit = [], []
        try:
            for l in (job.dir / 'log.txt').read_text(errors='replace').splitlines():
                m = re.search(r'\[skip\] program \d+ \((.*?)\)', l)
                if m and m[1] not in ' '.join(notes): notes.append(f'{m[1]} is not in this IPA.')
                m = re.search(r'\[(jit|vk)-record\] program (\d+) (p\d+) ([0-9A-Fa-f]{16}) (.*?)(?:"|$)', l)
                if m:
                    e = next((j for j in jit if j['tag'] == m[3]), None)
                    if not e: e = {'program': int(m[2]), 'tag': m[3], 'profile': m[4], 'name': m[5].strip(), 'kinds': []}; jit.append(e)
                    if m[1] not in e['kinds']: e['kinds'].append(m[1])
        except OSError: pass
        for j in jit:
            notes.append(f'{j["name"]} needs one more step to run well: open it from the game\'s menu and wait for its title screen (slow, maybe several minutes), then close the game. '
                         f'Do that twice. Then in IPAs tap “Make {j["name"]} fast”.')
        side = out / f'{dst.stem}.jit.json'
        if jit: side.write_text(json.dumps({'programs': jit}))
        else: side.unlink(missing_ok=True)
        job.set(state='done', stage='done', progress=1.0, ipa=str(dst), detail='', eta=None, notes=notes)
        job.log(f'done: {dst.name}')
        return 0
    except BaseException as e:
        job.log(traceback.format_exc())
        try:
            from . import cleanup
            msg = cleanup.friendly(e, job.dir); cleanup.after_failure(job.dir, job.log)
        except Exception: msg = str(e)
        job.set(state='failed', error=msg); return 1
    finally:
        sys.stdout, sys.stderr = so, se
        shutil.rmtree(job.dir / 'input/keys', ignore_errors=True)   # never keep a copy of the keys
