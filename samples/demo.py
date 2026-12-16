"""demo.py — 用来验证 Python 高亮：装饰器、f-string、三引号、类型标注。"""

from __future__ import annotations

import dataclasses
from typing import Iterable

MAX_RETRY = 3


@dataclasses.dataclass(slots=True)
class Point:
    x: float
    y: float

    def norm(self) -> float:
        return (self.x**2 + self.y**2) ** 0.5


def collect(points: Iterable[Point], limit: int = 10) -> list[Point]:
    """按模长挑出最远的几个点。

    文档字符串本身也是高亮的一部分。
    """
    ranked = sorted(points, key=Point.norm, reverse=True)
    return ranked[:limit]


def main() -> None:
    pts = [Point(i, i * 1.5) for i in range(20)]
    for p in collect(pts, 3):
        print(f"point=({p.x:.1f}, {p.y:.1f}) norm={p.norm():.3f}")
    assert len(pts) > 0, "样本不该是空的"


if __name__ == "__main__":
    main()

import pandas as pd

df = pd.DataFrame({"a":[1,2,3,45]})

df

df = pd.DataFrame({"a":[1,2,3,4]})

df

import numpy as np

np.nan
