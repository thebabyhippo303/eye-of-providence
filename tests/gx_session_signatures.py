#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The session interface's declarations against the renderer's definitions, without building the renderer.

Every `extern "C"` definition of a sagas_gx_* call or nimbus_gx_api in the renderer's sources is written, unchanged
but for its body and visibility attribute, as a redeclaration after <providence/gx_session.h> in one C++ file. A
declaration that differs from its definition (return or parameter types) is then a compile error. Every definition
must also be declared in the header, and every call the header declares must have a definition.

    python3 -I tests/gx_session_signatures.py [SOURCE_ROOT] [--cxx clang++]"""
import pathlib, re, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") else ".").resolve()
cxx = sys.argv[sys.argv.index("--cxx") + 1] if "--cxx" in sys.argv else "c++"
sources = sorted((root / "renderer/base/native/sagas").glob("*.cpp"))
pattern = re.compile(r'extern\s+"C"\s+(?:__attribute__\(\(visibility\("default"\)\)\)\s+)?([^;{}()]*?\b((?:sagas_gx_\w+)|nimbus_gx_api))\s*(\([^)]*\))\s*\{')
definitions = {}
def android_only(text, at):
    # Is offset `at` inside a branch that only Android builds compile (#if defined(__ANDROID__) / #ifdef __ANDROID__,
    # not its #else)? A desktop library does not export what is defined there.
    stack = []
    for line in text[:at].splitlines():
        d = line.strip()
        if re.match(r"#\s*(if|ifdef|ifndef)\b", d):
            negated = d.startswith("#ifndef") or "!defined" in d.replace(" ", "")
            stack.append(["__ANDROID__" in d and not negated, "__ANDROID__" in d and negated])
        elif re.match(r"#\s*(elif|else)\b", d) and stack:
            stack[-1] = [stack[-1][1], stack[-1][0]]
        elif re.match(r"#\s*endif\b", d) and stack:
            stack.pop()
    return any(only for only, _ in stack)

for path in sources:
    text = path.read_text(errors="replace")
    for m in pattern.finditer(text):
        if android_only(text, m.start()):
            continue
        definitions.setdefault(m.group(2), f"{m.group(1)}{m.group(3)}")
header = (root / "include/providence/gx_session.h").read_text() + (root / "include/providence/gx_api.h").read_text()
declared = set(re.findall(r"\b((?:sagas_gx_\w+)|nimbus_gx_api)\s*\(", re.sub(r"/\*.*?\*/|//[^\n]*", "", header, flags=re.S)))
missing = sorted(set(definitions) - declared)
extra = sorted(declared - set(definitions))
with tempfile.TemporaryDirectory() as tmp:
    tu = pathlib.Path(tmp) / "signatures.cpp"
    tu.write_text("#include <providence/gx_session.h>\nextern \"C\" {\n" + "".join(f"{d};\n" for d in definitions.values()) + "}\n")
    r = subprocess.run([cxx, "-std=c++17", "-fsyntax-only", "-Wall", "-Werror", f"-I{root / 'include'}", str(tu)], capture_output=True, text=True)
print(f"{len(definitions)} definitions, {len(declared)} declarations")
for name in missing: print(f"FAIL: {name} is defined but not declared in <providence/gx_session.h>")
for name in extra: print(f"FAIL: {name} is declared but has no definition")
if r.returncode: print("FAIL: declarations differ from definitions:\n" + r.stderr[:3000])
ok = not missing and not extra and r.returncode == 0
print("SIGNATURES PASS" if ok else "SIGNATURES FAIL")
sys.exit(0 if ok else 1)
