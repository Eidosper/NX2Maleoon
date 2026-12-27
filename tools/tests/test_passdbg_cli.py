# -*- coding: utf-8 -*-
"""D-2 单测：passdbg_cli 的按完整 FS key 聚合比较（离线、不连设备）。

运行（项目根目录）：
  python -B -m unittest discover -s tools/tests -p "test_passdbg_cli.py" -v
"""
import os
import re
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
if TOOLS not in sys.path:
    sys.path.insert(0, TOOLS)
import passdbg_cli as pcl  # noqa: E402

VS1 = "1111111111111111"
VS2 = "2222222222222222"


def dl(fs, vs=VS1, count=3, modern=True, blend="0x0", mask="0xff"):
    """一条 draw 行。modern=False 模拟旧格式（没有 vp/sc/tgt）。"""
    s = "  draw: vs %s fs %s blend %s colour mask %s count %d" % (vs, fs, blend, mask, count)
    if modern:
        s += " vp 0.0,0.0,1600.0x900.0 sc 0,0,1600x900 tgt 1600x900"
    return s


def idx(*passes):
    """passes: [(pass_id, declared|None, [draw 行...])]；declared=None 时自动取行数。"""
    out = []
    for pid, decl, lines in passes:
        if decl is None:
            decl = sum(1 for l in lines if "draw:" in l)
        out.append("pass %d: %d draws" % (pid, decl))
        out.append("  c0: ser 22 1600x900 nvnfmt 0x25 vk 37")
        out.extend(lines)
    return "\n".join(out) + "\n"


class AggTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pd_test_")
        self.n = 0

    def tearDown(self):
        self.tmp.cleanup()

    def w(self, text):
        self.n += 1
        p = os.path.join(self.tmp.name, "t%02d.txt" % self.n)
        with open(p, "wb") as f:
            f.write(text.replace("\n", os.linesep).encode("utf-8"))
        return p

    def run_agg(self, a_texts, b_texts):
        a = [self.w(t) for t in (a_texts if isinstance(a_texts, list) else [a_texts])]
        b = [self.w(t) for t in (b_texts if isinstance(b_texts, list) else [b_texts])]
        return pcl.agg_report(a, b)

    @staticmethod
    def row(lines, key):
        for l in lines:
            if l.startswith("FS %s |" % key):
                return l
        return None

    # 1. 拆分与合并：A 两个 pass 分别 [K,K]、[J]；B 一个 pass [J,K,K]
    def test_split_merge(self):
        K, J = "123456780000000a", "123456780000000b"
        lines, code = self.run_agg(
            idx((0, None, [dl(K), dl(K)]), (1, None, [dl(J)])),
            idx((0, None, [dl(J), dl(K), dl(K)])),
        )
        self.assertEqual(code, 0)
        rk, rj = self.row(lines, K), self.row(lines, J)
        self.assertTrue(rk and rj)
        self.assertIn("A=2 | B=2 | delta=+0", rk)
        self.assertIn("A=1 | B=1 | delta=+0", rj)
        self.assertIn("A_passes=p0", rk)      # K 在 A 的 p0（拆在 p1 的 J 不影响）
        self.assertIn("A_passes=p1", rj)
        self.assertIn("B_passes=p0", rk)

    # 2. 只在一侧出现
    def test_only_one_side(self):
        K, J, T = "123456780000000a", "123456780000000b", "123456780000000c"
        lines, code = self.run_agg(
            idx((0, None, [dl(K), dl(J), dl(J)])),
            idx((0, None, [dl(K), dl(T)])),
        )
        self.assertEqual(code, 0)
        rj, rt = self.row(lines, J), self.row(lines, T)
        self.assertIn("A=2 | B=0 | delta=-2 | 仅A", rj)
        self.assertIn("A=0 | B=1 | delta=+1 | 仅B", rt)

    # 3. 同前缀：必须按完整 key 分组，不能合并
    def test_same_prefix(self):
        K1, K2 = "1234567800000001", "1234567800000002"
        lines, code = self.run_agg(
            idx((0, None, [dl(K1)])),
            idx((0, None, [dl(K2)])),
        )
        self.assertEqual(code, 0)
        self.assertIsNotNone(self.row(lines, K1))
        self.assertIsNotNone(self.row(lines, K2))
        self.assertIn("仅A", self.row(lines, K1))
        self.assertIn("仅B", self.row(lines, K2))

    # 4. 同 FS 不同 VS：总数保留，细分项显示变化
    def test_same_fs_diff_vs(self):
        K = "123456780000000a"
        lines, code = self.run_agg(
            idx((0, None, [dl(K, vs=VS1)])),
            idx((0, None, [dl(K, vs=VS2)])),
        )
        self.assertEqual(code, 0)
        rk = self.row(lines, K)
        self.assertIn("A=1 | B=1 | delta=+0", rk)
        self.assertIn("VS变化", rk)
        self.assertIn("A_vs=%s" % VS1, rk)
        self.assertIn("B_vs=%s" % VS2, rk)

    # 5. 单笔 count 改变：绘制数仍 1/1，仅几何信息不同
    def test_count_change_is_geometry_only(self):
        K = "123456780000000a"
        lines, code = self.run_agg(
            idx((0, None, [dl(K, count=6)])),
            idx((0, None, [dl(K, count=512)])),
        )
        self.assertEqual(code, 0)
        rk = self.row(lines, K)
        self.assertIn("A=1 | B=1 | delta=+0", rk)
        self.assertIn("几何信息不同", rk)
        self.assertNotIn("VS变化", rk)
        # 计数表本身不能把 count 当次数
        self.assertNotIn("count=512", rk)

    # 6. 不完整：声明 5 只解析到 4 → 标出 pass 与缺口，主比较拒收
    def test_incomplete_rejected(self):
        K = "123456780000000a"
        lines, code = self.run_agg(
            idx((3, 5, [dl(K), dl(K), dl(K), dl(K)])),
            idx((0, None, [dl(K)])),
        )
        self.assertEqual(code, 2)
        txt = "\n".join(lines)
        self.assertIn("p3 声明 5 解析 4（缺 1）", txt)
        self.assertIn("主比较拒收（A 侧不可比）", txt)
        self.assertFalse(any(l.startswith("FS ") for l in lines))

    # 7. 达到上限：pass 256 / draw 16384 → 疑似截断、拒收
    def test_truncation_rejected(self):
        K = "123456780000000a"
        p256 = "\n".join("pass %d: 0 draws" % i for i in range(256)) + "\n"
        lines, code = self.run_agg(p256, idx((0, None, [dl(K)])))
        self.assertEqual(code, 2)
        self.assertIn("疑似截断", "\n".join(lines))

        d16k = idx((0, None, [dl(K)] * 16384))
        lines, code = self.run_agg(d16k, idx((0, None, [dl(K)])))
        self.assertEqual(code, 2)
        self.assertIn("draw 数达到上限 16384（疑似截断）", "\n".join(lines))

    # 8. 空文件与零绘制要区分
    def test_empty_vs_zero_draws(self):
        lines, code = self.run_agg("", idx((0, None, [])))
        self.assertEqual(code, 2)
        self.assertIn("空文件/无 pass 行", "\n".join(lines))

        lines, code = self.run_agg(idx((0, None, [])), idx((0, None, [])))
        self.assertEqual(code, 0)
        txt = "\n".join(lines)
        self.assertIn("passes=1 声明=0 解析=0 | OK", txt)
        self.assertFalse(any(l.startswith("FS ") for l in lines))

    # 9. 旧格式（无 vp/sc/tgt）：保留完整 FS，缺字段为未知，不伪造 0x0
    def test_old_format(self):
        K = "123456780000000a"
        old = idx((0, None, [dl(K, modern=False)]))
        passes, anomalies = pcl.parse_index_text(old)
        self.assertEqual(anomalies, [])
        d = passes[0]["draws"][0]
        self.assertEqual(d["fs"], K)
        self.assertIsNone(d["vp"])
        self.assertIsNone(d["sc"])
        self.assertIsNone(d["tgt"])
        self.assertNotIn("0x0", repr((d["vp"], d["sc"], d["tgt"])))
        # 旧格式也能聚合比较
        lines, code = self.run_agg(old, idx((0, None, [dl(K, modern=False)])))
        self.assertEqual(code, 0)
        self.assertIn("A=1 | B=1 | delta=+0", self.row(lines, K))

    # 10. 时序交替：同侧多帧 J/T 轮换、K 稳定 → 标波动/需复核，不能判缺失
    def test_temporal_alternation(self):
        K, J, T = "123456780000000a", "123456780000000b", "123456780000000c"
        fa = idx((0, None, [dl(K), dl(J)]))
        fb = idx((0, None, [dl(K), dl(T)]))
        b = idx((0, None, [dl(K), dl(J)]))
        lines, code = self.run_agg([fa, fb], b)
        self.assertEqual(code, 0)
        rj, rt, rk = self.row(lines, J), self.row(lines, T), self.row(lines, K)
        self.assertIn("delta=需复核", rj)
        self.assertIn("波动/需复核", rj)
        self.assertIn("delta=需复核", rt)
        self.assertNotIn("仅A", rj)   # 不能因为某帧没有就定性为缺失
        self.assertNotIn("仅B", rt)
        self.assertIn("A=1/1 | B=1 | delta=+0", rk)

    # 11. 长输入：上万行、重复 key，单次累计后排序
    def test_long_input(self):
        keys = ["%016x" % (0xabc0000000000000 + i) for i in range(100)]
        a_lines, b_lines = [], []
        for i in range(12000):
            k = keys[i % 100]
            a_lines.append(dl(k, count=(i % 7) + 3))
            if i % 3 != 0:
                b_lines.append(dl(k, count=(i % 7) + 3))
        a = idx((0, None, a_lines))
        b = idx((0, None, b_lines))
        t0 = time.time()
        lines, code = self.run_agg(a, b)
        dt = time.time() - t0
        self.assertEqual(code, 0)
        self.assertTrue(lines)
        self.assertLess(dt, 10.0)
        # A 每个 key 120 次
        rk = self.row(lines, keys[0])
        self.assertIn("A=120 | B=80 | delta=-40", rk)

    # 旧接口回归：load_index/summary/diff 仍能用
    def test_legacy_helpers(self):
        K = "123456780000000a"
        p = self.w(idx((2, None, [dl(K), dl(K)])))
        ps = pcl.load_index(p)
        self.assertEqual(len(ps), 1)
        self.assertEqual(ps[0]["id"], 2)
        self.assertEqual(len(ps[0]["fs"]), 2)
        pcl.summary(p)
        pcl.diff(p, p)


class AggStrictTest(unittest.TestCase):
    """b220 / review2 D-2：严格模式边界（编号连续性/重复/16 位键/缺项/同帧总数旁证）。"""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pd_strict_")
        self.n = 0

    def tearDown(self):
        self.tmp.cleanup()

    def w(self, text, name=None):
        self.n += 1
        p = os.path.join(self.tmp.name, name or ("s%02d.txt" % self.n))
        with open(p, "wb") as f:
            f.write(text.replace("\n", os.linesep).encode("utf-8"))
        return p

    def test_pass_id_gap_rejected(self):
        K = "123456780000000a"
        a = self.w(idx((0, None, [dl(K)]), (2, None, [dl(K)])))
        b = self.w(idx((0, None, [dl(K)])))
        lines, code = pcl.agg_report([a], [b])
        self.assertEqual(code, 2)
        self.assertIn("pass 编号非从 0 连续", "\n".join(lines))
        self.assertFalse(any(l.startswith("FS ") for l in lines))

    def test_duplicate_pass_id_rejected(self):
        K = "123456780000000a"
        a = self.w(idx((0, None, [dl(K)]), (0, None, [dl(K)])))
        b = self.w(idx((0, None, [dl(K)])))
        lines, code = pcl.agg_report([a], [b])
        self.assertEqual(code, 2)
        self.assertIn("pass 编号重复", "\n".join(lines))

    def test_short_fs_rejected(self):
        K = "123456780000000a"
        a = self.w(idx((0, None, [dl(K[:8])])))
        b = self.w(idx((0, None, [dl(K)])))
        lines, code = pcl.agg_report([a], [b])
        self.assertEqual(code, 2)
        self.assertIn("16 位十六进制", "\n".join(lines))

    def test_missing_geometry_is_unknown_not_different(self):
        K = "123456780000000a"
        a = self.w(idx((0, None, [dl(K, modern=False)])))
        b = self.w(idx((0, None, [dl(K)])))
        lines, code = pcl.agg_report([a], [b])
        self.assertEqual(code, 0)
        row = next(l for l in lines if l.startswith("FS %s |" % K))
        self.assertIn("delta=+0", row)
        self.assertNotIn("几何信息不同", row)
        self.assertIn("几何信息未知(缺项: vp,sc,tgt)", row)

    def test_common_field_count_difference_kept(self):
        K = "123456780000000a"
        a = self.w(idx((0, None, [dl(K, count=3)])))
        b = self.w(idx((0, None, [dl(K, count=7)])))
        lines, code = pcl.agg_report([a], [b])
        self.assertEqual(code, 0)
        row = next(l for l in lines if l.startswith("FS %s |" % K))
        self.assertIn("几何信息不同(count)", row)

    def test_total_sidecar(self):
        K = "123456780000000a"
        body = idx((0, None, [dl(K)]))
        a = self.w(body, "f7_index.txt")
        # 无旁证：注明尾段未核实
        info, _ = pcl.assess_index(a)
        self.assertTrue(info["ok"])
        self.assertTrue(any("尾段未核实" in x for x in info["note"]))
        # 旁证一致 → 完整
        with open(os.path.join(self.tmp.name, "f7_total.txt"), "w", encoding="utf-8") as f:
            f.write("passdump: frame 7 passes=1 draws=1\n")
        info, _ = pcl.assess_index(a)
        self.assertTrue(info["ok"])
        self.assertTrue(any("完整" in x for x in info["note"]))
        # 旁证总数更大（尾段缺失）→ 拒收
        with open(os.path.join(self.tmp.name, "f7_total.txt"), "w", encoding="utf-8") as f:
            f.write("passdump: frame 7 passes=2 draws=5\n")
        info, _ = pcl.assess_index(a)
        self.assertFalse(info["ok"])
        self.assertTrue(any("同帧日志总数不一致" in x for x in info["reject"]))
        # b223 (review3): 旁证必须恰好一行且帧号与文件名一致，否则按无旁证（尾段未核实）
        with open(os.path.join(self.tmp.name, "f7_total.txt"), "w", encoding="utf-8") as f:
            f.write("passdump: frame 7 passes=1 draws=1\npassdump: frame 7 passes=9 draws=9\n")
        self.assertIsNone(pcl.total_sidecar(a))
        info, _ = pcl.assess_index(a)
        self.assertTrue(info["ok"])
        self.assertTrue(any("尾段未核实" in x for x in info["note"]))
        with open(os.path.join(self.tmp.name, "f7_total.txt"), "w", encoding="utf-8") as f:
            f.write("passdump: frame 8 passes=1 draws=1\n")
        self.assertIsNone(pcl.total_sidecar(a))
        info, _ = pcl.assess_index(a)
        self.assertTrue(info["ok"])
        self.assertTrue(any("尾段未核实" in x for x in info["note"]))


class CliFailureTest(unittest.TestCase):
    """b223 (review3): CLI 传输失败 / 缺指定图 / 索引与同帧总数不一致 → 非零退出；带槽后缀 png 能被拉取。"""

    class FakeHdc:
        def __init__(self, log="", files=None, send_ok=True):
            self.log = log
            self.files = files or {}
            self.send_ok = send_ok

        def recv(self, name):
            if name == "botw-native.log":
                return True, self.log.encode("utf-8")
            if name in self.files:
                return True, self.files[name]
            return False, b"missing"

        def send_bytes(self, data, name):
            return self.send_ok, ("ok" if self.send_ok else "fail")

    def _run(self, argv, fake):
        from unittest import mock
        with mock.patch.object(pcl, "Hdc", lambda b=None: fake), mock.patch.object(sys, "argv", argv):
            return pcl.main()

    def test_send_failure_nonzero(self):
        for argv in (["passdbg_cli.py", "req_next"], ["passdbg_cli.py", "req", "12"],
                     ["passdbg_cli.py", "skipfs", "c93c9179"], ["passdbg_cli.py", "onlyfs", "c93c9179"],
                     ["passdbg_cli.py", "attctl", "c93c9179:01"]):
            self.assertEqual(self._run(argv, self.FakeHdc(send_ok=False)), 1, argv)

    def test_pullpng_slot_suffix(self):
        index = idx((0, None, [dl("123456780000000a")]), (1, None, [dl("123456780000000b")])).encode("utf-8")
        files = {"passdump/f7/index.txt": index,
                 "passdump/f7/p000_c0.png": b"\x89PNG0a", "passdump/f7/p000_c1.png": b"\x89PNG0b",
                 "passdump/f7/p001_c0.png": b"\x89PNG1a"}
        with tempfile.TemporaryDirectory(prefix="pd_png_") as td:
            c = self._run(["passdbg_cli.py", "pullpng", td, "0"],
                          self.FakeHdc(log="passdump: frame 7 passes=2 draws=2\n", files=files))
            self.assertEqual(c, 0)
            self.assertEqual(sorted(os.listdir(td)), ["p000_c0.png", "p000_c1.png"])
            # 明确指定但缺失 → 非零
            c = self._run(["passdbg_cli.py", "pullpng", td, "0,1"], self.FakeHdc(log="passdump: frame 7 passes=2 draws=2\n", files={
                "passdump/f7/index.txt": index, "passdump/f7/p000_c0.png": b"x"}))
            self.assertEqual(c, 1)

    def test_pull_total_mismatch_nonzero(self):
        index = idx((0, None, [dl("123456780000000a")])).encode("utf-8")
        log = "passdump: frame 7 passes=1 draws=1\npassdump: frame 7 passes=1 draws=3\n"  # 最后一条与索引不符
        with tempfile.TemporaryDirectory(prefix="pd_pull_") as td:
            c = self._run(["passdbg_cli.py", "pull", td],
                          self.FakeHdc(log=log, files={"passdump/f7/index.txt": index}))
            self.assertNotEqual(c, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)