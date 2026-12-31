"""Exercise optional labels and physical source order in terminal and file modes."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

BASIC = str(Path(sys.argv.pop(1)).resolve())


def terminal(commands):
    return subprocess.run([BASIC], input=commands, capture_output=True, timeout=5)


class SourceEditing(unittest.TestCase):
    def test_hex_and_zero_padded_destinations(self):
        for destination, spelling in [(b'020', b'020'), (b'0x1a', b'0X1A'), (b'0002', b'0002')]:
            with self.subTest(destination=destination):
                source = b'10 GOTO ' + destination + b'\n' + spelling + b' PRINT "ok"\n'
                p = terminal(source + b'LIST\nRUN\n')
                self.assertEqual((p.returncode, p.stdout, p.stderr), (0, source + b'ok', b''))

    def test_textual_labels_keep_distinct_identity(self):
        source = b'1 PRINT "1"\n01 PRINT "2"\n0x1 PRINT "3"\n'
        p = terminal(source + b'LIST\nRUN\n01\nLIST\nRUN\n')
        kept = b'1 PRINT "1"\n0x1 PRINT "3"\n'
        self.assertEqual((p.returncode, p.stdout), (0, source + b'123' + kept + b'13'))

    def test_replace_in_place_delete_and_reappend(self):
        p = terminal(b'70 PRINT "a"\n0xA PRINT "b"\n2 PRINT "c"\n0Xa PRINT "B"\n'
                     b'RUN\n0XA\n0xa PRINT "d"\nLIST\nRUN\n')
        self.assertEqual((p.returncode, p.stdout),
                         (0, b'aBc70 PRINT "a"\n2 PRINT "c"\n0xa PRINT "d"\nacd'))

    def test_captured_file_parity(self):
        programs = [
            b'FOR I=1 TO 3\n PRINT I\nNEXT\n',
            b'  GOSUB 020\nPRINT "e"\nEND\n  020\nPRINT "s"\nRETURN\n',
            b'200 PRINT "y"\n\t3 PRINT "x"\nPRINT "z"\n',
            b'REM indentation, tabs, blank lines and trailing spaces\n\n\tPRINT "ok"  \n',
            b'1E-2 PRINT "x"\nGOTO 9\n0x100 END\n9 PRINT "y"\n',
        ]
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / 'source.bas'
            for i, src in enumerate(programs):
                for eol in (b'\n', b'\r', b'\r\n'):
                    with self.subTest(program=i, eol=eol):
                        source = src.replace(b'\n', eol)
                        path.write_bytes(source)
                        f = subprocess.run([BASIC, path], capture_output=True, timeout=5)
                        p = terminal(b'EDIT' + eol + source + b'.END' + eol + b'LIST' + eol + b'RUN' + eol)
                        self.assertEqual((f.returncode, f.stderr), (0, b''))
                        self.assertEqual((p.returncode, p.stdout, p.stderr), (0, src + f.stdout, b''))

    def test_capture_commands_are_program_text(self):
        p = terminal(b'EDIT\nNEW\nLIST\nQUIT\n.END\nLIST\n')
        self.assertEqual((p.returncode, p.stdout), (0, b'NEW\nLIST\nQUIT\n'))

    def test_capture_duplicates_reported_by_language(self):
        p = terminal(b'EDIT\n9 PRINT 1\n9 PRINT 2\n.END\nRUN\n')
        self.assertNotEqual(p.returncode, 0)
        self.assertIn(b'duplicate label', p.stderr.lower())

    def test_cancel_keeps_program_and_immediate_variables(self):
        p = terminal(b'20 PRINT "saved"\nX=8\nEDIT\nPRINT "draft"\n.CANCEL\nPRINT X\nRUN\n')
        self.assertEqual((p.returncode, p.stdout, p.stderr), (0, b'8saved', b''))

    def test_failed_edit_preserves_program(self):
        p = terminal(b'9 PRINT "saved"\nEDIT\nPRINT "never"\n' + b' ' * 1025 + b'\n.END\nRUN\n')
        self.assertNotEqual(p.returncode, 0)
        self.assertEqual(p.stdout, b'saved')
        self.assertTrue(p.stderr)

    def test_exact_capture_limit(self):
        full = (b'REM' + b' ' * 1020 + b'\n') * 32
        self.assertEqual(len(full), 32768)
        p = terminal(b'EDIT\n' + full + b'.END\nLIST\n')
        self.assertEqual((p.returncode, p.stdout, p.stderr), (0, full, b''))
        p = terminal(b'21 PRINT "old"\nEDIT\n' + full + b'\n.END\nRUN\n')
        self.assertNotEqual(p.returncode, 0)
        self.assertEqual(p.stdout, b'old')

    def test_empty_capture_and_eof(self):
        p = terminal(b'10 PRINT "never"\nEDIT\n.END\nLIST\nRUN\n')
        self.assertEqual((p.returncode, p.stdout, p.stderr), (0, b'', b''))
        p = terminal(b'EDIT\nPRINT "unfinished"\n')
        self.assertNotEqual(p.returncode, 0)
        self.assertTrue(p.stderr)
        self.assertEqual(p.stdout, b'')


if __name__ == '__main__':
    unittest.main()
