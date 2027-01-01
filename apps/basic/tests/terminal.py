"""Exercise the executable through its public REPL and .bas file interfaces."""

from pathlib import Path
import subprocess
import sys
import tempfile


BASIC = str(Path(sys.argv[1]).resolve())
COUNT = Path(__file__).resolve().parents[1] / "examples" / "count.bas"


def run(args=(), data=b"", expect=0, output=None):
    p = subprocess.run([BASIC, *args], input=data, capture_output=True, timeout=8)
    assert (p.returncode == 0) == (expect == 0), (args, p.returncode, p.stdout, p.stderr)
    if output is not None:
        assert p.stdout == output, (args, p.stdout, output, p.stderr)
    return p


run([COUNT], output=b"tick 1\ntick 2\ntick 3\ndone\n")
run(data=b'20 PRINT "stale"\n10 PRINT "hello"\n20 PRINT " !\\n"\n30 END\n30\nLIST\nRUN\nQUIT\n',
    output=b'20 PRINT " !\\n"\n10 PRINT "hello"\n !\nhello')
run(data=b'50 PRINT X\nX = 9\nPRINT X\nRUN\nNEW\nLIST\nRUN\n', output=b'90')
run(data=b'10 INPUT $A\r\n20 PRINT $A,"\\n"\r\nRUN\r\nTangerino\r\nQUIT\r\n',
    output=b'Tangerino\n')
run(data=b'PRINT "aZ\x7fb"\rPRINT "c"\r', output=b'abc')
run(data=b'x' * 1025 + b'\nPRINT "alive"\n', expect=1, output=b'alive')
run(data=b'PRINT "x"\x00junk\nPRINT "ok"\n', expect=1, output=b'ok')
run(data='PRINT "café\x7fA"\n'.encode(), output=b'cafA')
assert b'READY>' in run(['-i'], b'HELP\nQUIT\n').stdout
with tempfile.TemporaryDirectory() as directory:
    source = Path(directory) / 'program.bas'
    source.write_bytes(b'GOSUB 10\r\nEND\r\n10 PRINT "ok"\r\nRETURN\r\n')
    run([source], output=b'ok')
    source.write_text('INPUT "Name? ", $A\nPRINT $A\n', encoding='utf-8')
    run([source], b'Ada\n', output=b'Name? Ada')
    source.write_bytes(b'PRINT "oops"\x00')
    run([source], expect=1)
    source.write_bytes(b' ' * 32769)
    run([source], expect=1)
    run([Path(directory) / 'absent.bas'], expect=1)
print('Terminal and file tests passed')
