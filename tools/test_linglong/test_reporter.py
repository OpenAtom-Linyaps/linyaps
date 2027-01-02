# SPDX-FileCopyrightText: 2026 Hanabi
#
# SPDX-License-Identifier: LGPL-3.0-or-later

import unittest
from datetime import datetime
from pathlib import Path
from tempfile import TemporaryDirectory
from xml.etree import ElementTree

from .models import StepResult
from .reporter import generate_junit_xml, sanitize_cell


class TestSmokeReport(unittest.TestCase):
    def test_failure_preserves_text_without_terminal_formatting(self):
        message = "\033[38;5;214mID\033[0m\n\033[K\033[?25lA & B\033[?25h"
        result = StepResult(1, "list", "FAIL", 40, message)
        with TemporaryDirectory() as directory:
            path = Path(directory) / "report.xml"
            generate_junit_xml([result], datetime(2026, 1, 1), str(path))
            failure = ElementTree.parse(path).find(".//failure")
            self.assertEqual(failure.get("message"), "ID\nA & B")
            self.assertEqual(failure.text, "ID\nA & B")

    def test_preserves_literal_brackets_and_strips_control_characters(self):
        self.assertEqual(sanitize_cell("[0m\tdata\x00"), "[0m\tdata")
        self.assertEqual(sanitize_cell("失败\n普通文本 [1]"), "失败\n普通文本 [1]")
        self.assertEqual(sanitize_cell(42), 42)
