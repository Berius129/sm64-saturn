"""Which sound effects each level can play, read from the decomp's sources (build_sfx.py).

A level's objects are those its script places (OBJECT), its areas' macro objects and special
objects (through the preset tables), and whatever those spawn, transitively. An object's sounds
are the SOUND_* names in the source files of the functions its behavior script calls. Sounds
named in the rest of the game code (Mario, interactions, the camera, the HUD) are everybody's.

It errs on the side of too much: a file's names all count, whichever function they are in.
"""
import os
import re

TOKEN_SOUND = re.compile(r"\bSOUND_[A-Z0-9_]+\b")
TOKEN_BHV = re.compile(r"\bbhv[A-Z]\w*\b")


def _read(path):
    with open(path, errors="replace") as f:
        return f.read()


def level_numbers(sm64):
    """{level folder: LEVEL_* number} from levels/level_defines.h (LEVEL_NONE is 0)"""
    out = {}
    n = 0
    for line in _read(os.path.join(sm64, "levels", "level_defines.h")).splitlines():
        m = re.match(r"\s*(DEFINE_LEVEL|STUB_LEVEL)\((.*)\)", line)
        if not m:
            continue
        n += 1
        args = [a.strip() for a in m.group(2).split(",")]
        if m.group(1) == "DEFINE_LEVEL":
            out[args[3]] = n
    return out


def _behavior_scripts(sm64):
    """{bhv name: (native functions, behaviors it spawns)} from data/behavior_data.c"""
    text = _read(os.path.join(sm64, "data", "behavior_data.c"))
    out = {}
    for m in re.finditer(r"const BehaviorScript (bhv\w+)\[\] = \{(.*?)\n\};", text, re.S):
        body = m.group(2)
        natives = set(re.findall(r"CALL_NATIVE\((\w+)\)", body))
        spawns = set(TOKEN_BHV.findall(body)) - {m.group(1)}
        out[m.group(1)] = (natives, spawns)
    return out


def _game_files(sm64):
    files = []
    for root, _, names in os.walk(os.path.join(sm64, "src", "game")):
        files += [os.path.join(root, n) for n in names if n.endswith(".c")]
    return files


def _presets(sm64):
    """{preset name: bhv} for macro and special objects"""
    out = {}
    for line in _read(os.path.join(sm64, "include", "macro_presets.inc.c")).splitlines():
        m = re.match(r"\s*/\*\s*(\w+)\s*\*/\s*\{\s*(bhv\w+)", line)
        if m:
            out[m.group(1)] = m.group(2)
    for line in _read(os.path.join(sm64, "include", "special_presets.inc.c")).splitlines():
        m = re.match(r"\s*\{\s*(special_\w+),.*,\s*(bhv\w+)\s*\}", line)
        if m:
            out[m.group(1)] = m.group(2)
    return out


def _level_objects(sm64, folder, presets):
    bhvs = set()
    root = os.path.join(sm64, "levels", folder)
    for dirpath, _, names in os.walk(root):
        for n in names:
            if not n.endswith(".c"):
                continue
            text = _read(os.path.join(dirpath, n))
            for line in text.splitlines():
                if re.match(r"\s*OBJECT\w*\(", line):
                    bhvs |= set(TOKEN_BHV.findall(line))
            for preset in re.findall(r"(?:MACRO_OBJECT\w*|SPECIAL_OBJECT\w*)\s*\(\s*/\*preset\*/\s*(\w+)", text):
                if preset in presets:
                    bhvs.add(presets[preset])
    return bhvs


def usage(sm64, folders):
    """(sounds every level may play, {level number: sounds of that level's objects})"""
    scripts = _behavior_scripts(sm64)
    presets = _presets(sm64)
    numbers = level_numbers(sm64)
    defined_in, file_sounds, file_bhvs = {}, {}, {}
    common = set()
    for path in _game_files(sm64):
        text = _read(path)
        file_sounds[path] = set(TOKEN_SOUND.findall(text))
        file_bhvs[path] = set(TOKEN_BHV.findall(text))
        for fn in re.findall(r"^\w[\w\s\*]*?\b(\w+)\s*\([^;{)]*\)\s*\{", text, re.M):
            defined_in[fn] = path
        # Not a behavior's own file: everybody's (src/game/*.c, not src/game/behaviors/)
        if os.path.basename(os.path.dirname(path)) == "game":
            common |= file_sounds[path]

    def sounds_of(bhvs):
        seen, todo, out = set(), list(bhvs), set()
        while todo:
            b = todo.pop()
            if b in seen or b not in scripts:
                continue
            seen.add(b)
            natives, spawns = scripts[b]
            todo += spawns
            for fn in natives:
                path = defined_in.get(fn)
                if path is None or os.path.basename(os.path.dirname(path)) == "game":
                    continue  # generic helpers: already in the common set
                out |= file_sounds[path]
                todo += file_bhvs[path]
        return out

    levels = {}
    for folder in folders:
        if folder in numbers:
            levels[numbers[folder]] = sounds_of(_level_objects(sm64, folder, presets))
    return common, levels
