"""The sentences Reluxe's own menus show, from the code: every string literal (adjacent ones joined) that isn't a log
line's, an environment variable's or a file's. ui_strings.py [file...]: one a line, with where it is.

runtime/ui/lang_pt.inc translates them; ui_strings.py --check lists the English it has that the code no longer does.
"""
import re
import sys

FILES = ['runtime/ui/menu.mm', 'runtime/ui/launcher.mm', 'runtime/ui/controls_ui.mm', 'runtime/ui/osk.mm',
         'runtime/ui/option_rows.mm', 'runtime/ui/clean_ui.h']
LIT = r'"(?:[^"\\\n]|\\.)*"'


def blank_comments(s):
    out = []
    for m in re.finditer(LIT + r"|'(?:[^'\\\n]|\\.)+'|//[^\n]*|/\*.*?\*/|[^\"'/]+|.", s, re.S):
        t = m.group()
        out.append(re.sub(r'[^\n]', ' ', t) if t.startswith(('//', '/*')) else t)
    return ''.join(out)


def strings(path):
    s = blank_comments(open(path, encoding='utf-8').read())
    for m in re.finditer(LIT + r'(?:\s*' + LIT + ')*', s):
        t = ''.join(re.findall(LIT, m.group())).replace('""', '')
        before = s[max(0, m.start() - 60):m.start()]
        if re.search(r'(LOG|fprintf\(stderr,|getenv|strcmp|strncmp|strstr|fopen|#include|setenv|sscanf|strcasecmp)\s*\(?\s*$|#include\s*$|LOG\($',
                     before):
            continue
        yield s.count('\n', 0, m.start()) + 1, t[1:-1]


def check():
    """The translation's English that the code no longer has (a changed sentence shows in English until it's there too)."""
    code = [t for p in FILES + ['runtime/hle/bindings.c', 'runtime/settings.c', 'runtime/gamebuild.c'] for _, t in strings(p)]
    inc = blank_comments(open('runtime/ui/lang_pt.inc', encoding='utf-8').read())
    gone = []
    for m in re.finditer(r'\{((?:\s*' + LIT + r')+),\s*((?:\s*' + LIT + r')+)\}', inc):
        en = ''.join(x[1:-1] for x in re.findall(LIT, m.group(1)))
        words = max(re.split(r'%(?:\d+\$)?[-+#0-9.]*(?:ll|l|z)?[sdiuxXfg]', en), key=len)  # (put together from parts there)
        if not any(words.strip() in t for t in code):
            gone.append(en)
    for en in gone:
        print('not in the code:', en[:150])
    print(len(gone), 'of the translation\'s sentences are not in the code')


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    if '--check' in sys.argv:
        check()
        sys.exit()
    for p in [a for a in sys.argv[1:] if not a.startswith('--')] or FILES:
        for n, t in strings(p):
            if re.search(r'[A-Za-z]{2}', t) and not t.startswith(('##', 'LARECOMP')):
                print(f'{p.split("/")[-1]}:{n}|{t}')
