"""Player shells: one per nxnative game profile, built on a Mac by the "Player shells" workflow (shells-data branch, <nxnative commit>/shell-<title ID>.zip).
The app carries none; the one a build needs is downloaded once (17 MB) and kept in Application Support/Shells/<commit>."""
import ctypes, json, os
from pathlib import Path

REPO = 'jakebway/nxnativeios'


def commit():
    return (Path(os.environ['NXB_UPSTREAM']) / '.nxb_commit').read_text().strip() if (Path(os.environ['NXB_UPSTREAM']) / '.nxb_commit').is_file() else ''


def supported(tid):
    """nxnative has a game profile for this title ID (a game without one cannot be built: nxnative needs per-game work on a Mac first)"""
    g = Path(os.environ['NXB_UPSTREAM']) / 'dm/games'
    lst = g / 'supported.txt'
    return (g / tid.upper()).is_dir() or (lst.is_file() and tid.upper() in lst.read_text().split())


def phone_profile(support, tid):
    """where the profile of a game made on a phone lives (Application Support/Profiles/<title ID>); the build is given the folder as its profile folder"""
    return Path(support) / 'Profiles' / tid.upper()


def get(tid, cache, bundled, log, progress=None):
    """The shell zip for tid (the app's own copy if it has one, else the cached download, else downloaded now), with the game's profile put in place. Returns the shell's path.
    A small profile (the kind made on a phone) is fetched again every time: a profile that was fixed arrives, and the shell and the profile made on a phone kept from the old one are replaced."""
    import hashlib, shutil
    tid = tid.upper(); name = f'shell-{tid}.zip'
    c = commit(); d = Path(cache) / (c or 'any'); d.mkdir(parents=True, exist_ok=True)
    prof = Path(os.environ['NXB_UPSTREAM']) / 'dm/games' / tid
    own = phone_profile(Path(cache).parent, tid)
    pz = d / f'profile-{tid}.zip'
    if not pz.is_file() or pz.stat().st_size < 200_000:   # a profile made on a phone is tiny; a registered game's (its shader tables) never changes within a commit
        try: _fetch(c, pz.name, pz, tid, log, 'the game profile')
        except RuntimeError:
            if not pz.is_file(): raise   # offline: the copy kept from the last time
    sha = hashlib.sha1(pz.read_bytes()).hexdigest()
    if (own / 'game.tsv').is_file():
        if (own / '.zipsha').is_file() and (own / '.zipsha').read_text() == sha: prof = own   # a profile made on a phone, kept outside dm/games (see phone_profile), still the current one
        else: shutil.rmtree(own, ignore_errors=True)
    if not prof.is_dir():
        import zipfile
        with zipfile.ZipFile(pz) as zf: zf.extractall(prof.parent)
        if not prof.is_dir(): raise RuntimeError(f'{pz.name} holds no profile for {tid}')
    def empty_map(d):   # a profile whose shader map holds no row was never brought up on a Mac: only the survey made it
        try: return not any(l.strip() and not l.startswith(('#', 'package\t')) for l in (d / 'shader_map.tsv').read_text(errors='replace').splitlines())
        except OSError: return False
    if ((prof / '.phone-made').is_file() or empty_map(prof)) and prof != own:   # made on a phone from the game's own files: not a registered profile, so the build fills in its shader tables (the way a game's own provisional profile is) instead of comparing them with empty ones
        own.parent.mkdir(parents=True, exist_ok=True); shutil.rmtree(own, ignore_errors=True); shutil.copytree(prof, own); shutil.rmtree(prof, ignore_errors=True)
        (own / '.zipsha').write_text(sha)
    try:   # a game of several programs (Super Mario 3D All-Stars): each program has a profile of its own, which the build reads too
        progs = [w.split('=', 1)[1] for l in (prof / 'game.tsv').read_text().splitlines() if l.startswith('programs\t') for w in l.split('\t', 1)[1].split() if '=' in w]
    except OSError: progs = []
    for gid in progs:
        gid = gid.upper(); gp = prof.parent / gid
        if (gp / 'game.tsv').is_file(): continue
        sz = d / f'profile-{gid}.zip'
        if not sz.is_file():
            log(f'shell: downloading the profile of program {gid}')
            _fetch(c, sz.name, sz, gid, log, f'the game profile of program {gid}')
        import zipfile
        with zipfile.ZipFile(sz) as zf: zf.extractall(prof.parent)
        if not (gp / 'game.tsv').is_file(): raise RuntimeError(f'{sz.name} holds no profile for {gid}')
    if bundled and (Path(bundled) / name).is_file(): return Path(bundled) / name
    z = d / name; stamp = d / f'shell-{tid}.sha'
    if z.is_file() and (not stamp.is_file() or stamp.read_text() != sha): z.unlink()   # built from another profile than this one
    ident = d / f'shell-{tid}.id'; known = ident.read_text() if ident.is_file() else ''
    try:   # which build the published player is (a few bytes, every build): a player built again (a fix in the patches) replaces the cached one
        _fetch(c, ident.name, ident, tid, log, 'the player\'s version')
        if z.is_file() and ident.read_text() != known: z.unlink(); log('shell: a newer player was published')
    except RuntimeError: pass   # offline, or a player published before versions: the cached one
    if z.is_file() and z.stat().st_size > 1_000_000: return z
    log(f'shell: downloading the player for {tid} (about 17 MB, once)')
    _fetch(c, name, z, tid, log, 'the player', progress)
    stamp.write_text(sha)
    return z


def _fetch(c, name, z, tid, log, what, progress=None):
    for old in z.parent.parent.iterdir():   # shells of an older nxnative are of no use once the app moved on
        if old != z.parent and old.is_dir():
            import shutil; shutil.rmtree(old, ignore_errors=True)
    url = f'https://raw.githubusercontent.com/{REPO}/shells-data/{c + "/" if c else ""}{name}'
    f = ctypes.CDLL(None).nxb_download
    CB = ctypes.CFUNCTYPE(None, ctypes.c_longlong, ctypes.c_longlong)
    f.argtypes = [ctypes.c_char_p, ctypes.c_char_p, CB, ctypes.c_char_p, ctypes.c_int]
    last = [-1]
    def cb(done, total):
        if progress and total > 0:
            p = int(done * 100 / total)
            if p != last[0]: last[0] = p; progress(done / total)
    cbp = CB(cb); err = ctypes.create_string_buffer(512); part = z.with_suffix('.part')
    rc = f(url.encode(), str(part).encode(), cbp, err, 512)
    if rc == 404: raise RuntimeError(f'{what} for {tid} is not built yet (the "Player shells" workflow builds one for every game nxnative supports). Try again once it has run')
    if rc != 0: raise RuntimeError(f'could not download {what} for {tid} ({err.value.decode(errors="replace") or f"HTTP {rc}"}). Check the internet connection and try again')
    os.replace(part, z)
