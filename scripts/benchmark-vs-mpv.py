#!/usr/bin/env python3
"""Compatibility wrapper delegating to `tests/benchmark_mpv_compare.py`.

Maintains the `scripts/benchmark-vs-mpv.py` entrypoint while sharing the
schema-validated `mpv_comparison` runner, path redaction, and English Markdown
table generator implemented in `tests/benchmark_mpv_compare.py`.
"""

from __future__ import annotations

from pathlib import Path
import sys

REPO_ROOT = Path(__file__).resolve().parent.parent
TESTS_DIR = REPO_ROOT / "tests"
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

from benchmark_mpv_compare import (  # noqa: E402, F401
    build_comparison_document,
    build_parser,
    discover_media_files,
    main,
    render_markdown_report,
    sanitize_clip_label,
    sanitize_document,
)

if __name__ == "__main__":
    raise SystemExit(main())
