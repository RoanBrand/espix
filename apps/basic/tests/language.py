"""Representative mpBASIC dialect cases against the native executable."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


CASES = [
    ('REM no output', ''),
    ('PRINT "a";1,"b"', 'a1b'),
    ('PRINT 2 + 3 * 4', '14'),
    ('PRINT (2 + 3) * 4', '20'),
    ('total = 2\nPRINT ToTaL + 1', '3'),
    ('$N = "Água"\nPRINT $N', 'Água'),
    ('PRINT 9007199254740993', '9007199254740993'),
    ('FOR I = 3 TO 1 STEP -1\nPRINT I\nNEXT', '321'),
    ('FOR A = 1 TO 2\nFOR B = 1 TO 2\nPRINT A, B, " "\nNEXT\nNEXT', '11 12 21 22 '),
    ('FOR I = 4 TO 2\nPRINT I\nNEXT\nPRINT "ok"', 'ok'),
    ('IF 0 THEN PRINT 9\nPRINT 2', '2'),
    ('IF 2 > 3 THEN\nPRINT "wrong"\nELSEIF 2 = 2 THEN\nPRINT "right"\nELSE\nPRINT "wrong"\nENDIF', 'right'),
    ('GOTO 20\n10 PRINT "a"\nEND\n20 PRINT "b"\nGOTO 10', 'ba'),
    ('GOSUB 100\nPRINT "back"\nEND\n100 PRINT "sub "\nRETURN', 'sub back'),
    ('PRINT 1 REM inline\nPRINT "\\n"', '1\n'),
]


def main():
    binary = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as directory:
        program = Path(directory) / 'example.bas'
        upstream = json.loads((Path(__file__).with_name('upstream_cases.json')).read_text(encoding='utf-8'))
        reference_cases = [case for group in upstream.values() for case in group]
        for source, expected in [*CASES, *reference_cases]:
            program.write_text(source, encoding='utf-8')
            p = subprocess.run([binary, program], capture_output=True, timeout=8)
            assert p.returncode == 0 and p.stdout == expected.encode(), (source, p.stdout, p.stderr)
        for source in ['GOTO 123', 'RETURN', 'FOR X=1 TO 2 STEP 0\nNEXT', 'PRINT "unterminated', '5 PRINT 1\n5 PRINT 2', 'PRINT $TIME']:
            program.write_text(source, encoding='utf-8')
            p = subprocess.run([binary, program], capture_output=True, timeout=8)
            assert p.returncode != 0 and p.stderr, source
    print(f'{len(reference_cases)} upstream examples, {len(CASES)} native examples and six error paths passed')


if __name__ == '__main__':
    main()
