"""Whole-program estimates and warnings from the checked ASM tree."""
import re
import subprocess
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SPELL = ROOT.parent / "src" / "spell"


def invoke(path, *args, stdin=None, check=True):
    return subprocess.run([SPELL, *args, path], input=stdin, text=True,
                          capture_output=True, check=check, timeout=60)


def estimate(directory, source):
    path = directory / "main.sp"
    path.write_text(source)
    report = invoke(path, "--complexity").stdout.splitlines()
    assert report[0].startswith("O("), report
    return report


def amount(line, unit):
    return int(re.search(rf"(\d+) {unit}", line)[1])


with tempfile.TemporaryDirectory() as tmp:
    directory = Path(tmp)
    report = estimate(directory, "a = [0] * 1000000000\n")
    assert report[0].startswith("O(1)") and "【警告】" in report[2], report
    assert amount(report[2], "bytes") >= 8_000_000_000, report

    report = estimate(directory, "a = [0; 70_000_000]\nb = [0; 70_000_000]\n")
    assert amount(report[2], "bytes") == 1_120_000_032 and "【警告】" in report[2], report

    report = estimate(directory, "i@1e9:\n    0\n")
    assert report[0].startswith("O(1)") and "【警告】" in report[1], report
    assert amount(report[1], "回相当") >= 1_000_000_000, report
    assert "【警告】" not in report[2], report

    report = estimate(directory, "i@1e18:\n    j@1e18:\n        0\n")
    assert "≥18446744073709551615" in report[1] and "【警告】" in report[1], report

    path = directory / "main.sp"
    path.write_text("i@1e100:\n    0\n")
    invalid = invoke(path, "--complexity", check=False)
    assert invalid.returncode != 0 and "int の範囲" in invalid.stderr, invalid

    report = estimate(directory, ">>n :: 1 <= n <= 200000000\na = [0; n]\n")
    assert amount(report[2], "bytes") == 1_600_000_016, report
    assert "2e8〜1e9" in report[1] and "要計測" in report[1], report
    assert "【警告】" in report[2], report

    # Modulo safety guideline: 2e8 iterations exceed safe 1.5e8 mod budget.
    report = estimate(directory, ">>n :: 1 <= n <= 200000000\ns = 0\ni@n:\n    s += i % 1000000007\n<<s\n")
    assert "【警告】" in report[1] and "1e9" in report[1], report
    assert amount(report[1], "回相当") > 1_000_000_000, report

    # Measured n=2e5 workloads fit within the 2 sec safe guideline (safety factor 0.25).
    report = estimate(directory, "d = Dict<int, int>()\ni@200000:\n    d[i] = i\n")
    assert "安全係数 0.25" in report[1] and "2e8 回以内、収まりそう" in report[1], report
    assert 35_000_000 <= amount(report[1], "回相当") <= 50_000_000, report

    report = estimate(directory, ">>n :: 1 <= n <= 200000\nd = DSU(n)\ni@n:\n    d.merge(i, 0)\n")
    assert "2e8 回以内、収まりそう" in report[1], report
    assert 15_000_000 <= amount(report[1], "回相当") <= 30_000_000, report

    report = estimate(directory, ">>n where(1 <= n <= 2e5)\ns = 0\ni@n:\n    j@n:\n        s += 1\n<<s\n")
    assert report[0].startswith("O(B(stdin) + n^2)"), report
    assert "【警告】" in report[1] and "未推定" not in "\n".join(report), report

    report = estimate(directory, ">>n where(n < 101)\na = [0; n + 1]\n")
    assert amount(report[2], "bytes") == 824 and "未推定" not in report[2], report

    report = estimate(directory, ">>n\na = [0; n]\ni@n:\n    0\n")
    assert all("判定未推定" in line for line in report[1:3]), report

    report = estimate(directory, ">>n where(1 <= n <= 10)\nn = in\na = [0; n]\n")
    assert all("判定未推定" in line for line in report[1:3]), report

    report = estimate(directory, ">>n\na = [0; n]\nb = [0; 200000000]\n")
    assert "未推定あり" in report[2] and "【警告】" in report[2], report

    # Dict memory overflow via general limit mechanism.
    report = estimate(directory, "d = Dict<int, int>()\ni@20000000:\n    d[i] = i\n")
    assert "【警告】" in report[1] and "【警告】" in report[2], report

    # ABC489C-style: [0]*n, i@n, concat, unique.sorted, Dict, cumsum, queries.
    abc489c = """\
>>n q where(1 <= n <= 2e5 && 1 <= q <= 2e5)
l = [0] * n
r = [0] * n
i@n:
    >>l[i] r[i]
s = [0] * q
e = [0] * q
i@q:
    >>s[i] e[i]
xs = (l + r + s + e).unique.sorted
id = Dict<int, int>()
i@xs.len:
    id[xs[i]] = i
d = [0] * (xs.len + 1)
i@n:
    d[id[l[i]]] += 1
    d[id[r[i]]] -= 1
c = d.cumsum
i@q:
    <<c[id[e[i]]] - c[id[s[i]]]
"""
    report = estimate(directory, abc489c)
    # [int] の sorted は基数ソートなので、整列の項は線形
    assert report[0].startswith("O(B(stdin) + n + q)"), report
    assert "未推定" not in "\n".join(report), report
    assert 200_000_000 <= amount(report[1], "回相当") <= 400_000_000, report
    assert "要計測" in report[1] and "収まりそう" in report[2], report
    assert len(report) == 6, report  # concise summary without per-line spam
    result = invoke(directory / "main.sp", stdin="2 2\n1 5\n3 7\n1 4\n3 7\n")
    assert result.stdout == "1\n-2\n" and result.stderr == "", result

    # Dict with pure O(1) lambda factory also avoids unknown diagnostics.
    abc489c_lambda = abc489c.replace("Dict<int, int>()", "Dict<int, int>(() -> int => 0)")
    report = estimate(directory, abc489c_lambda)
    assert report[0].startswith("O(B(stdin) + n + q)"), report
    assert "未推定" not in "\n".join(report), report

fixture = ROOT / "suites" / "test_complexity_compression.sp"
report = invoke(fixture, "--complexity").stdout.splitlines()
assert report[0].startswith("O(B(stdin) + n + q)"), report
assert "未推定" not in "\n".join(report), report
assert 30_000_000 <= amount(report[1], "回相当") <= 80_000_000, report
# asm バックエンドの [int] の整列は比較ソート
asm_report = invoke(fixture, "--backend=asm", "--complexity").stdout.splitlines()
assert asm_report[0].startswith("O(B(stdin) + (n + q) * log(n + q))"), asm_report
assert 80_000_000 <= amount(asm_report[1], "回相当") <= 200_000_000, asm_report
assert "2e8 回以内、収まりそう" in report[1] and "収まりそう" in report[2], report
assert len(report) == 6, report
result = invoke(fixture, stdin="4 4\n5 1 5 3\n0 1 4 5\n")
assert result.stdout == "0 1 2 4\n" and result.stderr == "", result
print("step 270: calibrated complexity thresholds and resource warnings passed")
