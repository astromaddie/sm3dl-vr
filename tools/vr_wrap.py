"""Copy one generated game file with some functions renamed to <name>_orig (SM3DL_VR builds).

  vr_wrap.py <generated .c> <output .c> <function>...

Only the definition is renamed, so calls inside the file, from other files and from lookup.c all
reach the host function of the original name (src/vr_camera.cpp), which calls <name>_orig.
"""

import sys
from pathlib import Path


def main():
    source, output, names = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3:]
    text = source.read_text()
    for name in names:
        old = f'void {name}(Ctx *RECOMP_RESTRICT ctx) {{'
        if text.count(old) != 1:
            raise SystemExit(f'{source.name}: no single definition of {name}')
        text = text.replace(old, f'void {name}_orig(Ctx *RECOMP_RESTRICT ctx) {{')
    output.parent.mkdir(parents=True, exist_ok=True)
    if not output.exists() or output.read_text() != text:
        output.write_text(text)


if __name__ == '__main__':
    main()
