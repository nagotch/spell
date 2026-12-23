# spell 標準ライブラリ prelude（責務別モジュール src/std/ へ分割済み）
# 競プロ基本セットの暗黙 prelude を維持しつつ、各モジュールは参照時のみ遅延ロードされる
from std.core import *
from std.io import *
from std.collections import *
from std.ds import *
from std.math import *
from std.geom import *
from std.algo import *
