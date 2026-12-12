#!/usr/bin/env python3
"""Exercise each benchmark executable using real files and non-ASCII arguments."""

import json
import subprocess
import sys
import tempfile
from pathlib import Path


def main() -> None:
    generator, video, get_buffer, realtime = sys.argv[1:]
    label = "解码测试 𠮷"
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary).resolve() / "基准 测试"
        media = root / "视频 𠮷.mp4"
        subprocess.run([
            generator, "--output", str(media), "--codec", "mpeg4", "--encoder", "mpeg4",
            "--pixel-format", "yuv420p", "--width", "128", "--height", "96",
            "--fps", "24", "--seconds", "1", "--bitrate", "200000",
        ], check=True, timeout=30)
        assert media.stat().st_size > 0

        for runner, arguments in (
            (video, ["--max-video-frames", "4"]),
            (get_buffer, ["--max-video-frames", "4", "--allocator", "default"]),
            (realtime, ["--max-presented-frames", "0", "--max-media-ms", "250"]),
        ):
            output = root / "结果" / f"{Path(runner).stem} 记录.json"
            subprocess.run([
                runner, "--input", str(media), "--output", str(output), "--label", label,
                *arguments,
            ], check=True, timeout=30)
            result = json.loads(output.read_text(encoding="utf-8"))
            assert result["completed"]
            assert result["label"] == label
            assert Path(result["input"]) == media
            timing = result["timing"]
            assert timing["max_rss_bytes"] > 0
            if runner == realtime:
                for key in ("rss_play_start_bytes", "rss_before_bytes", "rss_after_bytes"):
                    assert timing[key] > 0, timing
                assert timing["rss_growth_bytes"] == timing["rss_after_bytes"] - timing["rss_before_bytes"]


if __name__ == "__main__":
    main()
