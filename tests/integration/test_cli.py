"""Process-level CLI and MVP end-to-end integration tests."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


BINARY = Path(sys.argv[1]).resolve()
REPO_ROOT = Path(__file__).resolve().parents[2]
# Let unittest process only its own arguments.
del sys.argv[1]


class CliIntegrationTests(unittest.TestCase):
    def run_db(self, *arguments, input_text="", cwd=None):
        return subprocess.run(
            [str(BINARY), *arguments],
            input=input_text,
            text=True,
            capture_output=True,
            cwd=cwd,
            timeout=10,
        )

    def init_root(self, root: Path):
        result = self.run_db("-b", "--init", "--data_dir", str(root))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "")
        self.assertEqual(result.stderr, "")

    def test_help_exits_without_opening_storage(self):
        with tempfile.TemporaryDirectory() as temporary:
            missing_root = Path(temporary) / "should_not_exist"
            result = self.run_db(
                "--help", "--data_dir", str(missing_root),
                input_text="SELECT * FROM missing;\n",
            )
            self.assertEqual(result.returncode, 0)
            self.assertIn("Usage: mydb", result.stdout)
            self.assertNotIn("mydb> ", result.stdout)
            self.assertEqual(result.stderr, "")
            self.assertFalse(missing_root.exists())

    def test_batch_eof_has_no_banner_or_prompt(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.init_root(root)
            for argument in ("-b", "--batch"):
                with self.subTest(argument=argument):
                    result = self.run_db(argument, "--data_dir", str(root), input_text=" \n\t\n")
                    self.assertEqual(result.returncode, 0)
                    self.assertEqual(result.stdout, "")
                    self.assertEqual(result.stderr, "")

    def test_exit_stops_before_later_statements(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.init_root(root)
            for line in ("exit\n", "  exit \r\n"):
                with self.subTest(line=line):
                    result = self.run_db(
                        "-b", "--data_dir", str(root),
                        input_text=line + "CREATE DATABASE should_not_exist;\n",
                    )
                    self.assertEqual(result.returncode, 0)
                    self.assertEqual(result.stdout, "")
                    self.assertEqual(result.stderr, "")

    def test_interactive_mode_can_start_and_exit(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.init_root(root)
            result = self.run_db("--data_dir", str(root), input_text="SHOW DATABASES;\nexit\n")
            self.assertEqual(result.returncode, 0)
            self.assertIn("mydb> ", result.stdout)
            self.assertIn("DATABASES", result.stdout)
            self.assertEqual(result.stderr, "")

    def test_mvp_and_restart_persistence(self):
        mvp_sql = (REPO_ROOT / "examples" / "mvp.sql").read_text(encoding="utf-8")
        mvp_expected = (REPO_ROOT / "examples" / "mvp.expected").read_text(encoding="utf-8")

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.init_root(root)

            # Run full MVP script and compare byte-for-byte with examples/mvp.expected.
            result = self.run_db("-b", "--data_dir", str(root), input_text=mvp_sql)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, mvp_expected)
            self.assertEqual(result.stderr, "")

            # Reopen without --init using -d mvp_demo and verify persisted state.
            reopen = self.run_db(
                "-b", "--data_dir", str(root), "-d", "mvp_demo",
                input_text="SELECT id,gpa FROM student WHERE id=1;\nexit\n",
            )
            self.assertEqual(reopen.returncode, 0, reopen.stderr)
            self.assertEqual(reopen.stdout, "id,gpa\n1,3.90\n@\n")
            self.assertEqual(reopen.stderr, "")

            # Reopen with USE and run multi-line / multi-statement / string-with-semicolon SQL.
            fancy = self.run_db(
                "-b", "--data_dir", str(root),
                input_text=(
                    "USE mvp_demo;\n"
                    "INSERT INTO student\nVALUES (3, 'semi;colon', 4.00);\n"
                    "SELECT name FROM student WHERE id=3; SELECT id FROM student WHERE id=1;\n"
                ),
            )
            self.assertEqual(fancy.returncode, 0, fancy.stderr)
            self.assertEqual(
                fancy.stdout,
                "@\nrows\n1\n@\nname\nsemi;colon\n@\nid\n1\n@\n",
            )

    def test_recoverable_errors_continue_and_eof_fragment_reports_once(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.init_root(root)
            result = self.run_db(
                "-b", "--data_dir", str(root),
                input_text=(
                    "SELECT * FROM missing;\n"
                    "CREATE DATABASE recovered_db;\n"
                    "SHOW DATABASES;\n"
                    "SELECT id FROM"
                ),
            )
            self.assertEqual(result.returncode, 0)
            self.assertEqual(
                result.stdout,
                "!ERROR\nno database selected\n@\n"
                "@\n"
                "DATABASES\nrecovered_db\n@\n"
                "!ERROR\nsyntax error\n@\n",
            )

    def test_response_is_flushed_before_more_input(self):
        # Withhold the next statement and EOF until a result arrives, as the
        # course runner does. Run in a separate process to enforce a timeout.
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.init_root(root)
            probe = """
import subprocess, sys
with subprocess.Popen([sys.argv[1], '-b', '--data_dir', sys.argv[2]],
                      stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                      stderr=subprocess.PIPE, text=True) as process:
    process.stdin.write('SHOW DATABASES;\\n')
    process.stdin.flush()
    assert process.stdout.readline().strip() == 'DATABASES'
    assert process.stdout.readline().strip() == '@'
    process.stdin.write('exit\\n')
    process.stdin.flush()
    assert process.wait(timeout=3) == 0
"""
            subprocess.run([sys.executable, "-c", probe, str(BINARY), str(root)], check=True, timeout=5)

    def test_exclusive_lock_blocks_second_process_until_exit(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.init_root(root)
            probe = """
import subprocess, sys
with subprocess.Popen([sys.argv[1], '-b', '--data_dir', sys.argv[2]],
                      stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                      stderr=subprocess.PIPE, text=True) as first:
    first.stdin.write('SHOW DATABASES;\\n')
    first.stdin.flush()
    assert first.stdout.readline().strip() == 'DATABASES'
    assert first.stdout.readline().strip() == '@'

    second = subprocess.run([sys.argv[1], '-b', '--data_dir', sys.argv[2]],
                            input='SHOW DATABASES;\\n', text=True,
                            capture_output=True, timeout=5)
    assert second.returncode != 0
    assert second.stdout == ''
    assert 'mydb:' in second.stderr

    first.stdin.write('exit\\n')
    first.stdin.flush()
    assert first.wait(timeout=3) == 0

after = subprocess.run([sys.argv[1], '-b', '--data_dir', sys.argv[2]],
                       input='SHOW DATABASES;\\n', text=True,
                       capture_output=True, timeout=5)
assert after.returncode == 0
assert after.stdout == 'DATABASES\\n@\\n'
"""
            subprocess.run([sys.executable, "-c", probe, str(BINARY), str(root)], check=True, timeout=10)

    def test_init_reset_preserves_unrelated_files_and_rejects_unowned_dir(self):
        with tempfile.TemporaryDirectory() as temporary:
            # Unowned nonempty directory must be rejected by --init.
            unowned = Path(temporary) / "unowned"
            unowned.mkdir()
            (unowned / "keep.txt").write_text("existing data", encoding="utf-8")
            bad = self.run_db("-b", "--init", "--data_dir", str(unowned))
            self.assertNotEqual(bad.returncode, 0)
            self.assertEqual(bad.stdout, "")
            self.assertEqual((unowned / "keep.txt").read_text(encoding="utf-8"), "existing data")

            # Owned IDBS directory reset drops DBs, preserves unrelated files, and ignores stdin.
            owned = Path(temporary) / "owned"
            owned.mkdir()
            self.init_root(owned)
            created = self.run_db("-b", "--data_dir", str(owned), input_text="CREATE DATABASE temp_db;\n")
            self.assertEqual(created.returncode, 0)
            unrelated = owned / "keep.txt"
            unrelated.write_text("existing data", encoding="utf-8")

            reset = self.run_db(
                "-b", "--init", "--data_dir", str(owned),
                input_text="CREATE DATABASE ignored_db;\n",
            )
            self.assertEqual(reset.returncode, 0)
            self.assertEqual(reset.stdout, "")
            self.assertEqual(reset.stderr, "")
            self.assertEqual(unrelated.read_text(encoding="utf-8"), "existing data")

            check = self.run_db("-b", "--data_dir", str(owned), input_text="SHOW DATABASES;\n")
            self.assertEqual(check.returncode, 0)
            self.assertEqual(check.stdout, "DATABASES\n@\n")

    def test_startup_failures_do_not_write_to_stdout(self):
        cases = (
            ("--unknown",),
            ("--data_dir",),
            ("--data_dir", "--batch"),
            ("--file", "input.csv"),
            ("--table", "student"),
            ("--init", "--database", "campus"),
            ("-f", "input.csv", "-t", "student"),
        )
        for arguments in cases:
            with self.subTest(arguments=arguments):
                result = self.run_db(*arguments)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(result.stdout, "")
                self.assertIn("mydb:", result.stderr)

        with tempfile.TemporaryDirectory() as temporary:
            # Uninitialized directory fails on normal open (no silent auto-init).
            empty = Path(temporary) / "empty"
            empty.mkdir()
            uninit = self.run_db("-b", "--data_dir", str(empty), input_text="SHOW DATABASES;\n")
            self.assertNotEqual(uninit.returncode, 0)
            self.assertEqual(uninit.stdout, "")

            # -d with missing database fails cleanly without stdout output.
            root = Path(temporary) / "inited"
            root.mkdir()
            self.init_root(root)
            missing_db = self.run_db("-b", "--data_dir", str(root), "-d", "no_such_db")
            self.assertNotEqual(missing_db.returncode, 0)
            self.assertEqual(missing_db.stdout, "")
            self.assertIn("mydb:", missing_db.stderr)

    def test_extended_sql_and_isolated_data_roots(self):
        with tempfile.TemporaryDirectory() as temporary:
            root_a = Path(temporary) / "root_a"
            root_b = Path(temporary) / "root_b"
            self.init_root(root_a)
            self.init_root(root_b)

            sql_a = (
                "CREATE DATABASE db_a;\n"
                "USE db_a;\n"
                "CREATE TABLE items (\n"
                "    id INT NOT NULL,\n"
                "    tag VARCHAR(16) DEFAULT 'none',\n"
                "    note VARCHAR(16)\n"
                ");\n"
                "SHOW TABLES;\n"
                "DESC items;\n"
                "INSERT INTO items VALUES (1, 'ok', NULL), (2, NULL, 'x');\n"
                "SELECT items.id, items.tag FROM items WHERE items.id = 1 AND items.note IS NULL;\n"
                "SELECT items.id FROM items WHERE items.tag IS NULL AND items.note = 'x';\n"
                "DROP TABLE items;\n"
                "SHOW TABLES;\n"
                "DROP DATABASE db_a;\n"
                "SHOW DATABASES;\n"
            )
            res_a = self.run_db("-b", "--data_dir", str(root_a), input_text=sql_a)
            self.assertEqual(res_a.returncode, 0, res_a.stderr)
            self.assertEqual(res_a.stderr, "")
            self.assertIn("TABLES\nitems\n@\n", res_a.stdout)
            self.assertIn("Field,Type,Null,Default\n", res_a.stdout)
            self.assertIn("id,INT,NO,NULL\n", res_a.stdout)
            self.assertIn("tag,VARCHAR(16),YES,none\n", res_a.stdout)
            self.assertIn("id,tag\n1,ok\n@\n", res_a.stdout)
            self.assertIn("id\n2\n@\n", res_a.stdout)
            self.assertTrue(res_a.stdout.endswith("DATABASES\n@\n"))

            # root_b remains completely unaffected by root_a.
            res_b = self.run_db(
                "-b", "--data_dir", str(root_b),
                input_text="CREATE DATABASE db_b;\nSHOW DATABASES;\n",
            )
            self.assertEqual(res_b.returncode, 0, res_b.stderr)
            self.assertEqual(res_b.stdout, "@\nDATABASES\ndb_b\n@\n")

    def test_multipage_persistence_across_eof_and_exit(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.init_root(root)

            # Insert 80 rows of ~200 bytes each (>16KB, spanning multiple 8KB pages)
            # and exit via EOF.
            payload = "x" * 180
            inserts = "".join(
                f"INSERT INTO wide VALUES ({i}, '{payload}');\n"
                for i in range(1, 81)
            )
            setup_sql = (
                "CREATE DATABASE mp_db;\n"
                "USE mp_db;\n"
                "CREATE TABLE wide (id INT NOT NULL, body VARCHAR(200));\n"
                + inserts
                + "DELETE FROM wide WHERE id <= 10;\n"
                + "UPDATE wide SET body = 'updated' WHERE id = 80;\n"
            )
            first = self.run_db("-b", "--data_dir", str(root), input_text=setup_sql)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertEqual(first.stderr, "")

            # Reopen via -d, mutate again, and shut down via explicit 'exit'.
            second = self.run_db(
                "-b", "--data_dir", str(root), "-d", "mp_db",
                input_text=(
                    "SELECT id, body FROM wide WHERE id = 80;\n"
                    "DELETE FROM wide WHERE id = 11;\n"
                    "UPDATE wide SET body = 'second' WHERE id = 42;\n"
                    "exit\n"
                ),
            )
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertEqual(
                second.stdout,
                "id,body\n80,updated\n@\nrows\n1\n@\nrows\n1\n@\n",
            )

            # Reopen via USE and verify persisted state across pages.
            third = self.run_db(
                "-b", "--data_dir", str(root),
                input_text=(
                    "USE mp_db;\n"
                    "SELECT id FROM wide WHERE id <= 11;\n"
                    "SELECT id, body FROM wide WHERE id = 42;\n"
                    "SELECT id, body FROM wide WHERE id = 80;\n"
                ),
            )
            self.assertEqual(third.returncode, 0, third.stderr)
            self.assertEqual(
                third.stdout,
                "@\n"
                "id\n@\n"
                "id,body\n42,second\n@\n"
                "id,body\n80,updated\n@\n",
            )

    def test_cli_and_sql_import_examples(self):
        bootstrap = (REPO_ROOT / "examples" / "import-bootstrap.sql").read_text(encoding="utf-8")
        load_sql = (REPO_ROOT / "examples" / "import-load.sql").read_text(encoding="utf-8")
        verify_sql = (REPO_ROOT / "examples" / "import-verify.sql").read_text(encoding="utf-8")
        expected = (REPO_ROOT / "examples" / "import-verify.expected").read_text(encoding="utf-8")

        with tempfile.TemporaryDirectory() as temporary:
            cli_root = Path(temporary) / "cli"
            self.init_root(cli_root)
            self.assertEqual(self.run_db("-b", "--data_dir", str(cli_root), input_text=bootstrap, cwd=REPO_ROOT).returncode, 0)
            imp = self.run_db(
                "-b", "--data_dir", str(cli_root), "-d", "import_demo",
                "-t", "student", "-f", "examples/students.csv", cwd=REPO_ROOT,
            )
            self.assertEqual(imp.returncode, 0, imp.stderr)
            ver = self.run_db("-b", "--data_dir", str(cli_root), "-d", "import_demo", input_text=verify_sql, cwd=REPO_ROOT)
            self.assertEqual(ver.returncode, 0, ver.stderr)
            self.assertEqual(ver.stdout, expected)

            sql_root = Path(temporary) / "sql"
            self.init_root(sql_root)
            self.assertEqual(self.run_db("-b", "--data_dir", str(sql_root), input_text=bootstrap, cwd=REPO_ROOT).returncode, 0)
            ld = self.run_db("-b", "--data_dir", str(sql_root), "-d", "import_demo", input_text=load_sql, cwd=REPO_ROOT)
            self.assertEqual(ld.returncode, 0, ld.stderr)
            self.assertEqual(ld.stdout, "rows\n3\n@\n")
            ver2 = self.run_db("-b", "--data_dir", str(sql_root), "-d", "import_demo", input_text=verify_sql, cwd=REPO_ROOT)
            self.assertEqual(ver2.returncode, 0, ver2.stderr)
            self.assertEqual(ver2.stdout, expected)


if __name__ == "__main__":
    unittest.main(verbosity=2)
