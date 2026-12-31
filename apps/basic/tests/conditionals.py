"""Exercise conditional branch edges through the BASIC file entry point."""

from itertools import product
from pathlib import Path
import subprocess
import sys
import tempfile


def cases():
    # A branch ending at an ELSEIF in source order must not enter that ELSEIF.
    # Vary which preceding arm was selected, the nested guard and line labels.
    for first, inner, alternative, final, labels, prior_elseif in product((0, 1), repeat=6):
        start = 'IF 0 THEN\nPRINT "never"\nELSEIF' if prior_elseif else 'IF'
        branch = '80 ELSEIF' if labels else 'ELSEIF'
        end = '12 ENDIF' if labels else 'ENDIF'
        source = (f'{start} {first} THEN\nIF {inner} THEN PRINT "i"\n'
                  f'{branch} {alternative} THEN\nPRINT "e"\nELSE\nPRINT "f"\n'
                  f'{end}\nPRINT {final}')
        result = ('i' if inner else '') if first else ('e' if alternative else 'f')
        yield source, result + str(final), None

    yield ('IF 1 THEN\nIF 0 THEN PRINT 9\nELSEIF 1 / 0 THEN\nPRINT 8\nENDIF\nPRINT "ok"', 'ok', None)
    yield ('IF 0 THEN\nPRINT 9\nELSEIF 1 / 0 THEN\nPRINT 8\nENDIF', '', 3)
    yield ('FOR I = 0 TO 2\nGOSUB 40\nNEXT\nEND\n40 IF I < 2 THEN\n'
           'IF I = 1 THEN PRINT "b"\nELSEIF I = 2 THEN\nPRINT "c"\nENDIF\nRETURN', 'bc', None)
    yield ('GOTO 20\n30 IF 0 THEN\n20 ELSEIF 1 THEN\nPRINT "bad"\n'
           '10 ENDIF\nPRINT "ok"', 'ok', None)
    yield ('IF 1 THEN\nIF 0 THEN PRINT "bad" ELSE PRINT "ok"\n'
           'ELSEIF 1 / 0 THEN\nPRINT "bad"\nENDIF', 'ok', None)
    yield ('IF 1 THEN IF 0 THEN\nPRINT "bad"\nENDIF', '', 1)
    # Each inline IF which takes an ELSE is already matched. The reference
    # permits a following block IF in the ELSE arm and ends the inline arm at EOL.
    yield ('IF 0 THEN PRINT 9 ELSE IF 0 THEN\nPRINT 2\nELSE\nPRINT 3\nENDIF', '3', None)
    yield ('IF 1 THEN PRINT 9 ELSE IF 0 THEN\nPRINT 2\nELSE\nPRINT 3\nENDIF', '92', None)

    # Both binary operands are evaluated, even when the first determines the result.
    yield ('IF "x" OR 1 / 0 THEN PRINT 9', '', 1)
    yield ('IF 0 THEN\nELSEIF "" AND 1 / 0 THEN\nPRINT 9\nENDIF', '', 2)

    for condition, expected in [('""', 'F'), ('"x"', 'T'), ('"0"', 'T'), ('$S', 'T'), ('$EMPTY', 'F'),
                                ('NOT ""', 'T'), ('NOT $S', 'F'), ('$S AND 1', 'T'),
                                ('$S AND ""', 'F'), ('0 OR $S', 'T'), ('"" OR 0', 'F')]:
        yield f'$S="value"\nIF {condition} THEN PRINT "T" ELSE PRINT "F"', expected, None
        yield (f'$S="value"\nIF 0 THEN\nPRINT "bad"\nELSEIF {condition} THEN\nPRINT "T"\n'
               'ELSE\nPRINT "F"\nENDIF', expected, None)


def main():
    executable = Path(sys.argv[1]).resolve()
    count = 0
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / 'conditional.bas'
        for program, expected, error_line in cases():
            source.write_text(program, encoding='utf-8')
            result = subprocess.run([executable, source], capture_output=True, timeout=5)
            if error_line is None:
                passed = result.returncode == 0 and not result.stderr
            else:
                passed = result.returncode != 0 and f'line {error_line}:'.encode() in result.stderr
            assert passed and result.stdout == expected.encode(), (program, expected, result)
            count += 1
    print(f'{count} conditional branch and diagnostic cases passed')


if __name__ == '__main__':
    main()
