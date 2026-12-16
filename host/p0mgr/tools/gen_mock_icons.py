#!/usr/bin/env python3
"""生成 mock 假应用的 64x64 PNG 图标（纯 stdlib：zlib+struct），输出 C++ 头文件。

用法： python tools/gen_mock_icons.py > mock/icons_gen.h
生成的图标：渐变底 + 圆角边 + 5x7 点阵字母，纯假图，仅用于 mock 验收。
"""
import base64
import struct
import zlib

FONT = {
    "A": ["01110", "10001", "10001", "11111", "10001", "10001", "10001"],
    "B": ["11110", "10001", "10001", "11110", "10001", "10001", "11110"],
    "G": ["01110", "10001", "10000", "10111", "10001", "10001", "01110"],
    "D": ["11110", "10001", "10001", "10001", "10001", "10001", "11110"],
    "E": ["11111", "10000", "10000", "11110", "10000", "10000", "11111"],
}

APPS = [
    ("com.demo.alpha", "Alpha 记事", "A", (0x3B, 0x82, 0xF6)),
    ("com.demo.beta", "Beta 图库", "B", (0x10, 0xB9, 0x81)),
    ("com.demo.gamma", "Gamma 音乐", "G", (0xF5, 0x9E, 0x0B)),
    ("com.demo.delta", "Delta 设置", "D", (0x8B, 0x5C, 0xF6)),
    ("com.demo.epsilon", "Epsilon 计算器", "E", (0xEF, 0x44, 0x44)),
]

W = H = 64


def make_png(letter, rgb):
    rows = []
    # 圆角半径
    r = 12
    for y in range(H):
        row = bytearray()
        for x in range(W):
            # 渐变
            t = y / (H - 1)
            cr = int(rgb[0] * (0.72 + 0.28 * (1 - t)))
            cg = int(rgb[1] * (0.72 + 0.28 * (1 - t)))
            cb = int(rgb[2] * (0.72 + 0.28 * (1 - t)))
            a = 255
            # 圆角裁切
            cx = min(max(x, r), W - 1 - r)
            cy = min(max(y, r), H - 1 - r)
            dx, dy = x - cx, y - cy
            if dx * dx + dy * dy > r * r:
                a = 0
            # 点阵字母（放大 5 倍居中）
            gx = (x - (W - 5 * 5) // 2) // 5
            gy = (y - (H - 7 * 5) // 2) // 5
            if a and 0 <= gx < 5 and 0 <= gy < 7 and FONT[letter][gy][gx] == "1" and 0 <= (x - (W - 25) // 2) < 25 and 0 <= (y - (H - 35) // 2) < 35:
                cr = cg = cb = 255
            row += bytes((cr, cg, cb, a))
        rows.append(bytes(row))
    raw = b"".join(b"\x00" + r for r in rows)

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")
    return png


def main():
    print("// 由 tools/gen_mock_icons.py 生成，勿手改。")
    print("#pragma once")
    print("namespace p0mock {")
    print("struct MockAppIcon { const char* pkg; const char* label; const char* b64; };")
    print("static const MockAppIcon kMockApps[] = {")
    for pkg, label, letter, rgb in APPS:
        b64 = base64.b64encode(make_png(letter, rgb)).decode()
        # 折行，避免超长行
        parts = [b64[i:i + 120] for i in range(0, len(b64), 120)]
        joined = "\n        ".join('"%s"' % p for p in parts)
        print('    {"%s", "%s",\n        %s},' % (pkg, label, joined))
    print("};")
    print("static const int kMockAppCount = %d;" % len(APPS))
    print("}  // namespace p0mock")


if __name__ == "__main__":
    main()
