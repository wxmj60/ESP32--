# -*- coding: utf-8 -*-
"""把中国国界 GeoJSON 投影到 FY-4B 全圆盘云图像素，再映射到 128x160 屏幕坐标，
生成固件叠加数据 border.h（PROGMEM 折线，0xFF 分隔）。

用法: python gen_border.py <china_border.json> [out_header]
数据源: DataV.GeoAtlas 100000.json（源自自然资源部标准边界，含九段线）
"""
import json, math, sys
from pyproj import Transformer

# 云图几何（tools 校准：圆方程迭代拟合，残差 ~0.6px）
CX, CY, R_PX = 686.33, 685.61, 678.43
R_PROJ = 5434701.8          # GEOS 投影盘半径 (m)
H_M = 35786000              # FY-4B 静止轨道高度
LON0 = 105                  # 定点经度
# 固件 contain 缩放常量（display.cpp）
TFT_W, IMG_H = 128, 128
SRC_W, SRC_H = 1374, 1489   # NSMC 缩略图固定尺寸
SCALE = min(TFT_W / SRC_W, IMG_H / SRC_H)
DW = round(SRC_W * SCALE)   # 118
DH = round(SRC_H * SCALE)   # 128
OX, OY = (TFT_W - DW) // 2, (IMG_H - DH) // 2   # 5, 0

# 官方 FY-4B 中国区域真彩云图（GLL 等经纬度投影）坐标标定：
# 以 DataV 国界与官方自带国界线做 3 参数最小二乘拟合，叠加验证对齐
CHINA_LON0, CHINA_LAT1, CHINA_S = 58.90, 54.60, 21.21  # 1719x1080 缩略图像素/度
CHINA_SRC_W, CHINA_SRC_H = 1719, 1080
CHINA_DW, CHINA_DH = 128, 80
CHINA_OX, CHINA_OY = 0, (IMG_H - CHINA_DH) // 2         # 0, 24

TOL_DP = 0.30               # Douglas-Peucker 容差（屏幕像素）
MIN_LEN = 1.5               # 短于此长度的折线丢弃（屏幕像素）

# 城市标记（红色 3x3 实心方块，坐标点为中心）
MARKERS = [
    # (名称, lon, lat, RGB565)
    ("无锡", 120.31, 31.57, 0xF800),   # 红
]

tr = Transformer.from_crs(
    "+proj=longlat +datum=WGS84",
    "+proj=geos +lon_0=%d +lat_0=0 +h=%d +sweep=x +R=6378137 +units=m" % (LON0, H_M),
    always_xy=True)


def thumb_px(lon, lat):
    x, y = tr.transform(lon, lat)
    return CX + R_PX / R_PROJ * x, CY - R_PX / R_PROJ * y


def disp_xy(lon, lat):
    px, py = thumb_px(lon, lat)
    return px * SCALE + OX, py * SCALE + OY


def china_disp_xy(lon, lat):
    px = (lon - CHINA_LON0) * CHINA_S
    py = (CHINA_LAT1 - lat) * CHINA_S
    return (px * CHINA_DW / CHINA_SRC_W + CHINA_OX,
            py * CHINA_DH / CHINA_SRC_H + CHINA_OY)


def dp(points, tol):
    """Ramer-Douglas-Peucker 简化（保持折线端点）"""
    if len(points) < 3:
        return points
    def perp(p, a, b):
        ax, ay = a; bx, by = b; px_, py_ = p
        dx, dy = bx - ax, by - ay
        L2 = dx * dx + dy * dy
        if L2 == 0:
            return math.hypot(px_ - ax, py_ - ay)
        t = ((px_ - ax) * dx + (py_ - ay) * dy) / L2
        t = max(0.0, min(1.0, t))
        return math.hypot(px_ - (ax + t * dx), py_ - (ay + t * dy))
    dmax, idx = 0.0, 0
    for i in range(1, len(points) - 1):
        d = perp(points[i], points[0], points[-1])
        if d > dmax:
            dmax, idx = d, i
    if dmax > tol:
        left = dp(points[:idx + 1], tol)
        right = dp(points[idx:], tol)
        return left[:-1] + right
    return [points[0], points[-1]]


def main():
    src = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else 'border.h'
    g = json.load(open(src, encoding='utf-8'))['features'][0]['geometry']

    keep_main = set([0, 6, 7])          # 主国界、海南、台湾（其余岛屿按长度筛选）

    def build_polys(project):
        out = []
        for i, poly in enumerate(g['coordinates']):
            if i != 0 and i != 6 and i != 7 and not (267 <= i <= 276):
                continue
            pts = [project(p[0], p[1]) for p in poly[0]]
            cl = []
            for x, y in pts:
                if -1.0 <= x < TFT_W + 1 and -1.0 <= y < IMG_H + 1:
                    cl.append((min(max(x, 0), TFT_W - 1), min(max(y, 0), IMG_H - 1)))
            if len(cl) < 2:
                continue
            L = sum(math.hypot(cl[k + 1][0] - cl[k][0], cl[k + 1][1] - cl[k][1])
                    for k in range(len(cl) - 1))
            if L < MIN_LEN and i not in keep_main:
                continue
            simp = dp(cl, TOL_DP)
            if len(simp) < 2:
                continue
            out.append((i, simp))
        return out

    polys = build_polys(disp_xy)
    cpolys = build_polys(china_disp_xy)
    print('full disk: %d polylines, %d points' % (len(polys), sum(len(p[1]) for p in polys)))
    print('china reg: %d polylines, %d points' % (len(cpolys), sum(len(p[1]) for p in cpolys)))

    # 生成 C 头文件：uint8 (x,y) 对，折线以 0xFF 分隔
    def encode(pl):
        data = []
        for _, pts in pl:
            for x, y in pts:
                data.append(int(round(x)))
                data.append(int(round(y)))
            data += [0xFF, 0xFF]
        return data

    data = encode(polys)
    cdata = encode(cpolys)

    lines = []
    lines.append('// 自动生成 by tools/gen_border.py — 请勿手工编辑')
    lines.append('// 数据: DataV.GeoAtlas 100000.json（自然资源部标准边界，含九段线）')
    lines.append('// 投影: GEOS lon_0=105E h=35786km，圆心(686.33,685.61) R=678.43px 标定')
    lines.append('// 屏幕: %dx%d contain scale=%.7f ox=%d oy=%d，Douglas-Peucker %.2fpx' %
                 (TFT_W, IMG_H, SCALE, OX, OY, TOL_DP))
    lines.append('#pragma once')
    lines.append('#include <pgmspace.h>')
    lines.append('')
    lines.append('#define BORDER_COLOR_RGB565 0xFFE0  // 黄色国界线')
    lines.append('')
    # 城市标记表：屏幕坐标 + 颜色（固件画 3x3 实心方块）
    mx, my, mc = [], [], []
    for name, lon, lat, color in MARKERS:
        x, y = disp_xy(lon, lat)
        mx.append(int(round(x)))
        my.append(int(round(y)))
        mc.append(color)
        print('marker %-4s (%.4f,%.4f) -> disp (%d,%d)' % (name, lon, lat, mx[-1], my[-1]))
    lines.append('// 城市标记（实心三角，顶点朝上）：' + ', '.join(m[0] for m in MARKERS))
    lines.append('#define MARKER_N %d' % len(MARKERS))
    lines.append('static const uint8_t MARKER_X[] PROGMEM = {%s};' % ','.join(str(v) for v in mx))
    lines.append('static const uint8_t MARKER_Y[] PROGMEM = {%s};' % ','.join(str(v) for v in my))
    lines.append('static const uint16_t MARKER_COLOR[] = {%s};' %
                 ','.join('0x%04X' % v for v in mc))
    lines.append('')
    lines.append('static const uint16_t BORDER_DATA_LEN = %d;' % len(data))
    lines.append('static const uint8_t BORDER_DATA[] PROGMEM = {')
    for k in range(0, len(data), 24):
        lines.append('  ' + ','.join('%3d' % v for v in data[k:k + 24]) + ',')
    lines.append('};')

    # 官方中国区域图（等经纬度 GLL）叠加数据
    lines.append('')
    lines.append('// 官方中国区图（等经纬度 lon0=%.2f lat1=%.2f s=%.2f）-> 128x80 @(0,%d)' %
                 (CHINA_LON0, CHINA_LAT1, CHINA_S, CHINA_OY))
    cmx, cmy = [], []
    for name, lon, lat, color in MARKERS:
        x, y = china_disp_xy(lon, lat)
        cmx.append(int(round(x)))
        cmy.append(int(round(y)))
        print('marker %-4s china -> (%d,%d)' % (name, cmx[-1], cmy[-1]))
    lines.append('#define CHINA_MARKER_N %d' % len(MARKERS))
    lines.append('static const uint8_t CHINA_MARKER_X[] PROGMEM = {%s};' % ','.join(str(v) for v in cmx))
    lines.append('static const uint8_t CHINA_MARKER_Y[] PROGMEM = {%s};' % ','.join(str(v) for v in cmy))
    lines.append('static const uint16_t CHINA_BORDER_DATA_LEN = %d;' % len(cdata))
    lines.append('static const uint8_t CHINA_BORDER_DATA[] PROGMEM = {')
    for k in range(0, len(cdata), 24):
        lines.append('  ' + ','.join('%3d' % v for v in cdata[k:k + 24]) + ',')
    lines.append('};')

    open(out, 'w', encoding='utf-8').write('\n'.join(lines) + '\n')
    print('wrote', out, '(full %d bytes, china %d bytes)' % (len(data), len(cdata)))


if __name__ == '__main__':
    main()
