"""V2 CLI and real cryptographic recovery, using independent tiny PMKID fixtures."""
import argparse
import hashlib
import hmac
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

import make_fixtures as oracle


def capture(password, ssid=b"synthetic-v2"):
    ap, station = bytes.fromhex("020000000001"), bytes.fromhex("020000000002")
    pmk = hashlib.pbkdf2_hmac("sha1", password, ssid, 4096, 32)
    tag = hmac.new(pmk, b"PMK Name" + ap + station, hashlib.sha1).hexdigest()[:32]
    return f"WPA*01*{tag}*{ap.hex()}*{station.hex()}*{ssid.hex()}***\n"


class V2(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.hashes = self.root / "input.hc22000"
        self.output = self.root / "result.json"

    def run_engine(self, *args, codes=(0,)):
        run = subprocess.run([EXE, *map(str, args)], check=False, capture_output=True, text=True, timeout=30)
        self.assertIn(run.returncode, codes, run.stdout + run.stderr)
        return run

    def recover(self, password, *search, expected_batch=4096):
        self.hashes.write_text(capture(password), encoding="ascii")
        run = self.run_engine("recover", "--backend", BACKEND, "--hashes", self.hashes,
                              "--results-file", self.output, "--progress-json", *search)
        result = json.loads(self.output.read_text())
        self.assertEqual(result["schema"], 2)
        self.assertEqual(result["matches"][0]["password_hex"], password.hex())
        self.assertTrue(result["matches"][0]["verified"])
        self.assertEqual(result["hardware"]["backend"], BACKEND)
        if BACKEND == "hip":
            self.assertEqual(result["execution"]["batch_size"], expected_batch)
        for line in run.stdout.splitlines():
            self.assertEqual(json.loads(line)["schema"], 2)

    def test_hex_password_recovered(self):
        self.recover(b"ABCDEF12", "--mode", "mask", "--mask", "ABCDEF?H?H")

    def test_compact_repetition_recovery(self):
        self.recover(b"ABCDEF12", "--mode", "mask", "--mask", "ABCDEF?H{2}")
        words = self.root / "words.txt"
        words.write_text("abcdefgh\n", encoding="ascii")
        for mode, password in [("append", b"abcdefgh"), ("append", b"abcdefgh02"),
                               ("prepend", b"02abcdefgh")]:
            self.output.unlink()
            self.recover(password, "--mode", mode, "--wordlist", words, "--mask", "?d{0,4}",
                         "--batch-size", "16", expected_batch=16)

    def test_compact_mask_file_and_bounds(self):
        masks = self.root / "masks.txt"
        masks.write_text("prefix?1{2,3}\n", encoding="ascii")
        data = json.loads(self.run_engine("preview", "--mode", "mask", "--mask-file", masks,
                          "--charset1", "01", "--backend", "cpu").stdout)
        self.assertEqual(data["mask_ranges"], [{"minimum": 8, "maximum": 9}])
        self.assertEqual(data["valid_candidates"], "12")
        self.assertEqual(data["samples"][0]["text"], "prefix00")
        for mask in ["password?d{4,0}", "?H{16}", "?d{7,8}", "password?d{0,}"]:
            self.run_engine("preview", "--mode", "mask", "--mask", mask, codes=(1,))
        self.run_engine("preview", "--mode", "mask", "--mask", "?H{10}",
                        "--increment", codes=(1,))

    def test_exact_counts_and_file_limit_before_opening_sources(self):
        words = self.root / "words.txt"
        words.write_bytes(b"")
        args = ["preview", "--mode", "append", "--wordlist", words, "--backend", "cpu"]
        empty = json.loads(self.run_engine(*args, "--mask", "?d{0,4}").stdout)
        self.assertEqual((empty["raw_candidates"], empty["valid_candidates"], empty["samples"]),
                         ("0", "0", []))
        words.write_bytes(b"abcdefgh\nabcdefgh\n")
        overflow = self.run_engine(*args, "--mask", "?1{63}", "--charset1", "01", codes=(1,))
        self.assertIn("64-bit indexing", overflow.stderr)
        excess = self.run_engine("preview", "--mode", "mask", "--backend", "cpu",
                                 *(["--mask-file", self.root / "absent.txt"] * 33), codes=(1,))
        self.assertIn("At most 32 input files", excess.stderr)

    def test_all_modes_and_zero_suffix(self):
        words = self.root / "words.txt"
        words.write_text("abcdefgh\n", encoding="ascii")
        self.recover(b"abcdefgh", "--mode", "wordlist", "--wordlist", words)
        for mode, password in [("append", b"abcdefgh0"), ("prepend", b"0abcdefgh")]:
            self.output.unlink()
            self.recover(password, "--mode", mode, "--wordlist", words, "--mask", "?d",
                         "--increment", "--increment-min", "0", "--increment-max", "1")

    def test_native_bytes(self):
        words = self.root / "native.txt"
        password = "ąžuolas1".encode()
        words.write_bytes(password + b"\n")
        self.recover(password, "--mode", "wordlist", "--wordlist", words)

    def test_offset_resume_counts(self):
        self.hashes.write_text(capture(b"labpass99"), encoding="ascii")
        checkpoint = self.root / "checkpoint"
        args = ["recover", "--backend", BACKEND, "--hashes", self.hashes, "--mode", "mask",
                "--mask", "labpass?d{1,2}", "--batch-size", "1", "--candidate-limit", "1",
                "--results-file", self.output]
        self.run_engine(*args, "--candidate-offset", "9", "--checkpoint-file", checkpoint, codes=(4,))
        first = json.loads(self.output.read_text())
        self.run_engine(*args, "--resume-from", checkpoint, codes=(4,))
        second = json.loads(self.output.read_text())
        self.assertEqual([first["tested_candidates"], second["tested_candidates"]], ["1", "2"])
        self.assertEqual([first["total_candidates"], second["total_candidates"]], ["101", "101"])
        self.assertEqual([first["next_candidate"], second["next_candidate"]], ["10", "11"])

    def test_ordered_masks_and_limits(self):
        masks = self.root / "masks.txt"
        masks.write_text("second00\n", encoding="ascii")
        run = self.run_engine("preview", "--mode", "mask", "--mask", "first000",
                              "--mask-file", masks, "--mask", "third000", "--backend", "cpu",
                              "--time-limit", "48h", "--candidate-limit", "2")
        data = json.loads(run.stdout)
        self.assertEqual([x["text"] for x in data["samples"]], ["first000", "second00"])
        self.assertEqual(data["execution"]["time_limit_seconds"], "172800")

    def test_legacy_and_conflicting_options_rejected(self):
        base = ["preview", "--mode", "mask", "--mask", "password", "--backend", "cpu"]
        for option in ["--cpu", "--hybrid", "--runtime", "--limit", "--skip", "--session",
                       "--activity-json", "--hex-wordlist", "--pattern", "--device"]:
            self.run_engine(*base, option, "1", codes=(1,))
        self.run_engine(*base, "--device-index", "0", codes=(1,))
        self.run_engine("inspect", "--hashes", self.hashes, "--mask", "password", codes=(1,))
        self.assertFalse(self.output.exists())

    def test_empty_hybrid_mask_and_invalid_long_hex_fail(self):
        words = self.root / "words.txt"
        words.write_bytes(b"password\n")
        masks = self.root / "masks.txt"
        masks.write_bytes(b"# no masks\n")
        self.run_engine("preview", "--mode", "append", "--wordlist", words,
                        "--mask-file", masks, "--backend", "cpu", codes=(1,))
        words.write_bytes(b"41" * 100 + b"GG\n")
        self.run_engine("preview", "--mode", "wordlist", "--wordlist", words,
                        "--wordlist-format", "hex", "--backend", "cpu", codes=(1,))

    def test_wordlist_line_limit_includes_terminators(self):
        words = self.root / "words.txt"
        args = ["preview", "--mode", "wordlist", "--wordlist", words, "--backend", "cpu"]
        for data in [b"A" * (1024 * 1024), b"A" * (1024 * 1024 - 1) + b"\n"]:
            words.write_bytes(data)
            self.run_engine(*args)
        for data in [b"A" * (1024 * 1024) + b"\n", b"A" * (1024 * 1024) + b"\r"]:
            words.write_bytes(data)
            self.run_engine(*args, codes=(1,))

    def test_resolved_mask_ranges_are_per_source(self):
        data = json.loads(self.run_engine("preview", "--mode", "mask", "--mask", "Home?d?d?d?d?d?d",
                          "--mask", "Pass?d?d?d?d", "--increment", "--backend", "cpu").stdout)
        self.assertEqual(data["mask_ranges"], [{"minimum":8,"maximum":10},{"minimum":8,"maximum":8}])

    def test_hip_default_batch_matches_workload_and_preserves_override(self):
        exact = oracle.record(password=b"password") + "\n"
        mixed = exact + oracle.record(ssid=b"second-ssid", password=b"password") + "\n"
        args = ["preview", "--mode", "mask", "--mask", "password", "--backend", "hip",
                "--hashes", self.hashes]
        for records, expected in [(exact, 262144), (mixed, 4096), (capture(b"password"), 4096)]:
            self.hashes.write_text(records, encoding="ascii")
            preview = json.loads(self.run_engine(*args).stdout)
            self.assertEqual(preview["execution"]["batch_size"], expected)
            explicit = json.loads(self.run_engine(*args, "--batch-size", "8192").stdout)
            self.assertEqual(explicit["execution"]["batch_size"], 8192)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", required=True)
    parser.add_argument("--backend", choices=("cpu", "opencl", "vulkan", "hip"), default="cpu")
    options, remaining = parser.parse_known_args()
    EXE = str(Path(options.exe).resolve())
    BACKEND = options.backend
    unittest.main(argv=[__file__, *remaining])
