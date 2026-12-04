# Extract the unconditional source list of each Cemu library (first add_library block)
import re, sys, pathlib
src = pathlib.Path(sys.argv[1])
out = []
for d in ["Cafe","Common","util","Cemu","config","input","audio","imgui","resource"]:
    txt = (src/d/"CMakeLists.txt").read_text()
    m = re.search(r"add_library\(\s*(\w+)(.*?)\)", txt, re.S)
    files = [f for f in m.group(2).split() if re.search(r"\.(cpp|c|h|hpp)$", f)]
    files = [f"${{CEMU_SRC}}/{d}/{f}" for f in files if f.endswith((".cpp",".c"))]
    out.append(f"set(SRC_{d.upper()}\n  " + "\n  ".join(files) + "\n)\n")
print("\n".join(out))
