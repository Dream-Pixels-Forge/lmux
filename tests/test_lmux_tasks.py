#!/usr/bin/env python3
"""gui/lmux_tasks.py helpers that need no daemon or GTK."""

import os
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "gui"))
import lmux_tasks as lt  # noqa: E402


class TestSlug(unittest.TestCase):
    def test_words_and_limit(self):
        self.assertEqual(lt.slugify("Fix the LOGIN redirect!"), "fix-the-login-redirect")
        self.assertEqual(lt.slugify("   "), "task")
        long = lt.slugify("word " * 40)
        self.assertLessEqual(len(long), 40)
        self.assertFalse(long.endswith("-"))

    def test_non_ascii_is_dropped(self):
        self.assertEqual(lt.slugify("répare l'écran"), "r-pare-l-cran")


class TestAgentCommand(unittest.TestCase):
    def setUp(self):
        self._shell = os.environ.get("SHELL")
        os.environ["SHELL"] = "/bin/bash"

    def tearDown(self):
        if self._shell is None:
            os.environ.pop("SHELL", None)
        else:
            os.environ["SHELL"] = self._shell

    def test_known_agents(self):
        self.assertEqual(lt.agent_command("claude", "fix it", None),
                         "claude 'fix it'; exec /bin/bash")
        self.assertEqual(lt.agent_command("gemini", "fix it", None),
                         "gemini -i 'fix it'; exec /bin/bash")

    def test_prompt_flag_dropped_without_a_prompt(self):
        self.assertEqual(lt.agent_command("opencode", "", None), "opencode; exec /bin/bash")

    def test_prompt_is_quoted(self):
        cmd = lt.agent_command("codex", "rm -rf / ; echo $HOME `id`", None)
        self.assertEqual(cmd, "codex 'rm -rf / ; echo $HOME `id`'; exec /bin/bash")

    def test_override_and_no_agent(self):
        self.assertEqual(lt.agent_command("claude", "x", "make test"), "make test")
        self.assertIsNone(lt.agent_command(None, "x", None))


class TestWorktreesDir(unittest.TestCase):
    def test_per_repo_and_stable(self):
        os.environ["XDG_DATA_HOME"] = "/data"
        try:
            a = lt.worktrees_dir(Path("/src/app"))
            self.assertEqual(a, lt.worktrees_dir(Path("/src/app")))
            self.assertNotEqual(a, lt.worktrees_dir(Path("/other/app")))
            self.assertTrue(str(a).startswith("/data/lmux/worktrees/app-"))
        finally:
            os.environ.pop("XDG_DATA_HOME", None)


if __name__ == "__main__":
    unittest.main(verbosity=2)
