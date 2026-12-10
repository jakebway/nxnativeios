"""nxnativeios: the game IPA, put together on the phone. Replaces nxnative's dm/ios/tools/build_ipa.sh (xcodegen + xcodebuild + pack_ipa.py).

Inputs are build_ipa.sh's (the NSP script passes them in the environment, see build_ipa_from_nsp.py "ipa_env"), plus the player shell:
  GAME PATCHED ROMFS MSL_IOS GFXAPI AOC CONTROL DM_DISPLAY_NAME DM_BUNDLE_ID DM_APP_VERSION DM_LANG DM_SHOW_FPS DM_ICON DM_COPY_ROMFS DM_ENV_FILE
  NXB_SHELL   the unpacked shell app (Payload/DmIOS.app from shell-<title ID>.zip, release "shells")
PROGRAMS_TSV (a game of several programs, Super Mario 3D All-Stars): every program's modules in NXGame.framework under its tag p<N>, its tables in dm/p<N>, dm/programs.txt,
and its files under p<N>/ and msl/p<N>/ (in the app, or in the game files the player takes from Documents: patch 0007), as build_ipa.sh does.

The app gets: NXGame.framework (mkgameframework.py) in place of the embedded modules; dm/ the rewriter and shader tables and launcher.json, as
build_ipa.sh program_tables; romfs.img (or romfs/) with html/ and jit/ beside it, as stage_resources.sh; msl/b-<chain>[.img] (MSL source: patch 0002);
aoc/; Info.plist keys as project.yml sets them; the icon as PNG files (no asset catalog compiler on the phone).
"""
import os, plistlib, shutil, subprocess, sys, zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent.parent / 'tools')]   # mkgameframework.py: beside this file in the app, tools/ in the repository


class AssembleError(Exception): pass


def _say(log, s): (log or print)(s)


def _repo():
    return Path(os.environ.get('NXB_UPSTREAM') or HERE.parent / 'upstream').resolve()


def _game_py(repo, *args):
    r = subprocess.run([sys.executable, str(repo / 'dm/games/game.py'), *args], capture_output=True, text=True)
    if r.returncode: raise AssembleError(f'game.py {" ".join(args)}: {r.stdout.strip()[-300:]}')
    return r.stdout.strip()


def _copy(src, dst):
    src, dst = Path(src), Path(dst)
    if dst.exists() or dst.is_symlink(): shutil.rmtree(dst) if dst.is_dir() and not dst.is_symlink() else dst.unlink()
    dst.parent.mkdir(parents=True, exist_ok=True)
    if src.is_dir(): shutil.copytree(src, dst)
    else:
        try: os.link(src, dst)   # same volume: no second copy of a multi-GB file
        except OSError: shutil.copyfile(src, dst)


def tables(repo, game, patched, gfx, td, control, log=None):
    """build_ipa.sh program_tables: the rewriter's tables, the shader tables and the launcher's settings into td"""
    gd = Path(_game_py(repo, 'dir', game))
    td.mkdir(parents=True, exist_ok=True)
    for pat in ('*.fixups.tsv', '*.gates.tsv', '*.cuts.tsv', '*.obs.tsv'):
        found = list(Path(patched).glob(pat))
        if not found: raise AssembleError(f'no rewriter tables {pat} in {patched}')
        for f in found: shutil.copyfile(f, td / f.name)
    if (Path(patched) / 'nro.tsv').is_file(): shutil.copyfile(Path(patched) / 'nro.tsv', td / 'nro.tsv')
    need = ['shader_map.tsv', 'pso_manifest.tsv'] + ([] if gfx in ('vulkan', 'gl') else ['c1_full.tsv'])
    for f in need:
        if not (gd / f).is_file(): raise AssembleError(f'missing {gd / f}')
        shutil.copyfile(gd / f, td / f)
    if gfx not in ('vulkan', 'gl'):
        for f in ('cb_extent.tsv', 'shader_pairs.tsv', 'pso_pairs.tsv'):
            if (gd / f).is_file(): shutil.copyfile(gd / f, td / f)
    env = dict(os.environ, GFXAPI=gfx)
    r = subprocess.run([sys.executable, str(repo / 'dm/games/settings.py'), game, str(patched), str(control or ''), str(td / 'launcher.json')], capture_output=True, text=True, env=env)
    if r.returncode: raise AssembleError(f'launcher settings (settings.py): {r.stdout.strip()[-300:]}')
    _say(log, f'launcher: {r.stdout.strip()}')


def chain_version(repo):
    for line in (repo / 'dm/gfx/nvn/dmsh_chain.h').read_text().splitlines():
        if line.startswith('#define DMSH_CHAIN "'): return line.split('"')[1]
    raise AssembleError('no DMSH_CHAIN in dmsh_chain.h')


def _app_icon(icon, app, log):
    """The app's own nxb_icon_png (ImageIO) writes the 120 and 180 px PNGs from the game's JPEG: no Pillow on the phone"""
    try:
        import ctypes
        f = ctypes.CDLL(None).nxb_icon_png; f.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
        ok = all(f(str(icon).encode(), str(app / n).encode(), px) == 0 for px, n in ((120, 'NXIcon60x60@2x.png'), (180, 'NXIcon60x60@3x.png')))
        if ok: _say(log, f'app icon: the game\'s own ({Path(icon).name})')
        return ok
    except (AttributeError, OSError): return False


def icon_pngs(icon, app, log=None):
    """The game icon as PNG files named in CFBundleIcons (the shell has no compiled asset catalog for it). UIKit scales the 120 / 180 px files."""
    try:
        from PIL import Image   # optional; the app passes a PNG it made with UIKit instead (NXB_ICON_PNG)
    except ImportError: Image = None
    names = []
    png = os.environ.get('NXB_ICON_PNG')
    if png and Path(png).is_file():
        shutil.copyfile(png, app / 'NXIcon60x60@3x.png'); names = ['NXIcon60x60']
    elif Image and icon and Path(icon).is_file():
        im = Image.open(icon).convert('RGB')
        for px, n in ((120, 'NXIcon60x60@2x.png'), (180, 'NXIcon60x60@3x.png')): im.resize((px, px)).save(app / n)
        names = ['NXIcon60x60']
    elif icon and Path(icon).is_file() and _app_icon(icon, app, log): names = ['NXIcon60x60']
    else: _say(log, 'no icon PNG: the home-screen icon will be blank')
    return names


def assemble(out_ipa, log=None):
    e = os.environ; repo = _repo()
    game, patched, romfs, msl_ios = e['GAME'], Path(e['PATCHED']), Path(e['ROMFS']), Path(e['MSL_IOS'])
    gfx = e.get('GFXAPI') or 'nvn'
    progs = None   # [(index, profile, patched, RomFS, iOS shaders, graphics API)], program 0 first
    if e.get('PROGRAMS_TSV'):
        progs = []
        for l in Path(e['PROGRAMS_TSV']).read_text().splitlines():
            if not l.strip() or l.startswith('#'): continue
            n, gid, pt, rf, ms, gx = l.split('\t')[:6]
            progs.append((int(n), gid, Path(pt), Path(rf), Path(ms), gx or 'nvn'))
        progs.sort()
    if e.get('NXB_SHELL') and e['NXB_SHELL'] != 'None': shell = Path(e['NXB_SHELL'])
    else:   # the bundled shell for this game: shell-<title ID>.zip (release "shells"), unpacked once per build
        z = Path(e.get('NXB_SHELLS', '')) / f'shell-{game.upper()}.zip'
        if not z.is_file(): raise AssembleError(f'no player shell for {game} ({z.name}): add the title ID to the "Player shells" workflow and rebuild the app')
        dst = Path(e.get('W') or out_ipa.parent / 'ipa-work') / 'shell'; shutil.rmtree(dst, ignore_errors=True)
        with zipfile.ZipFile(z) as zf: zf.extractall(dst)
        apps = list((dst / 'Payload').glob('*.app'))
        if len(apps) != 1: raise AssembleError(f'{z.name} holds no app')
        shell = apps[0]
        for f in shell.rglob('*'):   # zipfile does not keep the executable bit
            if f.is_file() and f.name in ('DmIOS',): f.chmod(0o755)
    info_shell = shell / 'nxshell.json'
    if info_shell.is_file():
        import json; meta = json.loads(info_shell.read_text())
        if meta.get('game') != game: raise AssembleError(f'the player shell is for {meta.get("game")}, not {game}')
    work = Path(e.get('W') or out_ipa.parent / 'ipa-work'); stage = work / 'Payload'
    if stage.exists(): shutil.rmtree(stage)
    app = stage / shell.name
    _say(log, f'app: {e.get("DM_DISPLAY_NAME")} {e.get("DM_APP_VERSION")} ({e.get("DM_BUNDLE_ID")})')
    shutil.copytree(shell, app, symlinks=True)
    slim = e.get('DM_COPY_ROMFS', 'YES') == 'NO'
    hand = []   # (place in the game files, source): what the app hands over beside the IPA for the player's Documents (slim IPA)
    import mkgameframework as mk
    fw = app / 'Frameworks/NXGame.framework'; fw.mkdir(parents=True, exist_ok=True)
    rows = progs or [(None, game, patched, romfs, msl_ios, gfx)]
    secs = []
    for n, gid, pt, rf, ms, gx in rows:   # the game's code: NXGame.framework, each program's modules under its tag
        mods = _game_py(repo, 'modules', gid, str(pt)).split()
        jit = rf.parent / 'jit/jit.img'
        tag = '' if n is None else f'p{n}'
        _say(log, f'NXGame.framework{" " + tag if tag else ""}: {" ".join(mods)}{" + nn::jit image" if jit.is_file() else ""}')
        secs += mk.layout_sections(str(pt), mods, tag, str(jit) if jit.is_file() else None)
    mk.write_dylib(secs, str(fw / 'NXGame'), 'ios')
    (fw / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier': f'{e["DM_BUNDLE_ID"]}.NXGame', 'CFBundleExecutable': 'NXGame', 'CFBundlePackageType': 'FMWK',
        'CFBundleName': 'NXGame', 'CFBundleVersion': '1', 'CFBundleShortVersionString': '1.0', 'MinimumOSVersion': '26.0', 'CFBundleSupportedPlatforms': ['iPhoneOS']}))
    if progs: (app / 'dm').mkdir(parents=True, exist_ok=True); (app / 'dm/programs.txt').write_text(''.join(f'{r[0]}\n' for r in progs))
    for n, gid, pt, rf, ms, gx in rows:
        sub = '' if n is None else f'p{n}/'
        # tables
        ctl = (e.get('CONTROL') or rf.parent / 'control.nacp') if not n else rf.parent / 'control.nacp'
        tables(repo, gid, pt, gx, app / 'dm' / sub.rstrip('/') if sub else app / 'dm', ctl, log)
        # the game files (stage_resources.sh sync_romfs / beside_romfs)
        img = 'romfs.img' if rf.is_file() else 'romfs'
        if slim:
            if rf.is_file() and not progs:   # the identity of the image goes in, so the app only takes the image this build was made for
                sys.path.insert(0, str(repo / 'dm/tools')); import romfs_image
                (app / 'romfs.id').write_text(romfs_image.identity(str(rf), gid, e.get('DM_APP_VERSION') or '1.0', e.get('PKG', '')) + '\n')
            hand.append((sub + img, rf))
            for d in ('html', 'jit'):
                if (rf.parent / d).is_dir(): hand.append((sub + d, rf.parent / d))
        else:
            _copy(rf, app / (sub + img)); _say(log, f'game files: {sub}{rf.name}')
            for d in ('html', 'jit'):
                if (rf.parent / d).is_dir(): _copy(rf.parent / d, app / (sub + d))
        # shaders
        msldir = {'vulkan': 'vk', 'gl': 'gl'}.get(gx, 'b-' + chain_version(repo))
        src = ms / msldir
        if not src.is_dir() and not Path(str(src) + '.img').is_file(): raise AssembleError(f'no shader libraries at {src}')
        lib = src if src.is_dir() else Path(str(src) + '.img')
        if slim: hand.append((f'msl/{sub}{lib.name}', lib))   # the shader libraries travel with the game files (Documents/msl, patches 0004 / 0007)
        else: _copy(lib, app / 'msl' / (sub + lib.name))
        if n in (None, 0): gfx, msl0 = gx, msldir
    msldir = msl0
    if slim:
        w = Path(e.get('W') or out_ipa.parent / 'ipa-work'); w.mkdir(parents=True, exist_ok=True)
        (w / 'handover.tsv').write_text(''.join(f'{a}\t{b}\n' for a, b in hand))
        _say(log, 'game files: left out of the IPA; they go in the game files folder beside it (' + ', '.join(a for a, _ in hand) + ')')
    # DLC
    if e.get('AOC') and Path(e['AOC']).is_dir(): _copy(e['AOC'], app / 'aoc')
    env_lines = Path(e['DM_ENV_FILE']).read_text().splitlines() if e.get('DM_ENV_FILE') and Path(e['DM_ENV_FILE']).is_file() else []
    if e.get('NXB_LAUNCHER', '0') != '1' and not any(l.startswith('DM_LAUNCHER=') for l in env_lines):   # as on a Switch: no settings screen, the game starts at once (DM_LAUNCHER=1 in Documents/env.txt brings it back)
        env_lines.append('# NXnativeiOS: the game starts at once, as on a Switch (DM_LAUNCHER=1 in Documents/env.txt shows the settings screen)'); env_lines.append('DM_LAUNCHER=0')
    if env_lines: (app / 'dm').mkdir(parents=True, exist_ok=True); (app / 'dm/env.txt').write_text('\n'.join(env_lines) + '\n')
    # Info.plist, as project.yml / build_ipa.sh set it
    ip = app / 'Info.plist'; info = plistlib.loads(ip.read_bytes())
    # the packed language is the launcher's default for the Game language row (build_ipa.sh: "the game has no <lang>; packing <first>"), so the screen and the Info.plist agree
    lang = e.get('DM_LANG') or 'en-US'
    try:
        import json
        lj = json.loads((app / ('dm/p0/launcher.json' if progs else 'dm/launcher.json')).read_text())
        ld = next((x.get('default') for x in lj.get('settings', []) if x.get('env') == 'DM_LANG'), '')
        if ld and ld != lang: _say(log, f'game language: the game has no {lang}; packing {ld}, its first'); lang = ld
    except (OSError, ValueError): pass
    cat = _game_py(repo, game, 'app_category') if not e.get('DM_APP_CATEGORY') else e['DM_APP_CATEGORY']
    if cat: info['LSApplicationCategoryType'] = cat
    info.update(CFBundleIdentifier=e['DM_BUNDLE_ID'], CFBundleDisplayName=e.get('DM_DISPLAY_NAME') or game, CFBundleName=(e.get('DM_DISPLAY_NAME') or game)[:15],
                CFBundleShortVersionString=e.get('DM_APP_VERSION') or '1.0', CFBundleVersion=e.get('DM_APP_VERSION') or '1.0',
                DMShowFPS=e.get('DM_SHOW_FPS', '1') in ('1', 'YES'), DMLanguage=lang)
    if gfx not in ('vulkan', 'gl'): info['DMChain'] = msldir[2:]
    names = icon_pngs(e.get('DM_ICON'), app, log)
    if names: info['CFBundleIcons'] = {'CFBundlePrimaryIcon': {'CFBundleIconFiles': names, 'CFBundleIconName': names[0]}}
    ip.write_bytes(plistlib.dumps(info))
    sizes = sorted(((sum(f.stat().st_size for f in q.rglob('*') if f.is_file()) if q.is_dir() else q.stat().st_size, q.name) for q in app.iterdir()), reverse=True)
    _say(log, 'IPA contents: ' + ', '.join(f'{n} {b / 1e9:.1f} GB' for b, n in sizes[:5] if b > 5e7))
    pack(stage, out_ipa, log)
    shutil.rmtree(stage, ignore_errors=True)
    return out_ipa


def pack(stage, out_ipa, log=None):
    """Payload/ → the IPA. Large files are stored (the game files and shader images do not compress much, and the phone would take hours), small ones deflated."""
    out_ipa = Path(out_ipa); tmp = out_ipa.with_suffix('.ipa.part')
    files = sorted(p for p in stage.rglob('*') if p.is_file() or p.is_symlink())
    total = sum(p.stat().st_size for p in files if p.is_file()); done = 0; last = -1
    with zipfile.ZipFile(tmp, 'w', allowZip64=True) as z:
        # folder entries first, as the Mac route's zip has them (Payload/, Payload/X.app/, ...)
        for d in sorted({stage} | {d for d in stage.rglob('*') if d.is_dir() and not d.is_symlink()}):
            di = zipfile.ZipInfo(d.relative_to(stage.parent).as_posix() + '/', (1980, 1, 1, 0, 0, 0))
            di.create_system = 3; di.external_attr = (0o40755 << 16) | 0x10
            z.writestr(di, b'')
        for p in files:
            arc = p.relative_to(stage.parent).as_posix()
            if p.is_symlink():
                zi = zipfile.ZipInfo(arc); zi.create_system = 3; zi.external_attr = (0o120777 << 16)
                z.writestr(zi, os.readlink(p)); continue
            big = p.stat().st_size > (1 << 20)
            zi = zipfile.ZipInfo.from_file(p, arc); zi.compress_type = zipfile.ZIP_STORED if big else zipfile.ZIP_DEFLATED
            with open(p, 'rb') as src, z.open(zi, 'w', force_zip64=big) as dst:
                while chunk := src.read(8 << 20):
                    dst.write(chunk); done += len(chunk)
                    pct = done * 100 // max(1, total)
                    if pct != last and pct % 5 == 0: _say(log, f'pack IPA {pct}%'); last = pct
    os.replace(tmp, out_ipa)
    _say(log, f'IPA: {out_ipa} ({out_ipa.stat().st_size / 1e9:.2f} GB)')
