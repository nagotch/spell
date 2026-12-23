def t001() { return 3 - 45; }
def t002() { return 100 * 3; }
def t003() { return 0; }
def t004() { return 1; }
def t005() { return 42; }
def t006() { return 254; }
def t007() { return 255; }
def t008() { return 5+20-4; }
def t009() { return 10-3-2; }
def t010() { return 2*3+4; }
def t011() { return 2+3*4; }
def t012() { return (2+3)*4; }
def t013() { return 20/4; }
def t014() { return 7/2; }
def t015() { return 12 + 3 * ( 2 + 4 ); }
def t016() { return -10+20; }
def t017() { return -(3+5)+10; }
def t018() { return -3*+5+20; }
def t019() { return +42; }
def t020() { return -(-5); }
def t021() { return 2*-3+10; }
def t022() { return 0==1; }
def t023() { return 42==42; }
def t024() { return 0; }
def t025() { return 42; }
def t026() { return 0<1; }
def t027() { return 1<1; }
def t028() { return 2<1; }
def t029() { return 0<=1; }
def t030() { return 1<=1; }
def t031() { return 2<=1; }
def t032() { return 1>0; }
def t033() { return 1>1; }
def t034() { return 1>2; }
def t035() { return 1>=0; }
def t036() { return 1>=1; }
def t037() { return 1>=2; }
def t038() { return 1+2==3; }
def t039() { return 1<2==1; }
def t040() { return 10%3; }
def t041() { return 2+10%4; }
def t042() { return (0-10)%3; }
def t043() { return 1&&2; }
def t044() { return 1||0&&0; }
def t045() { return 0&&10%0; }
def t046() { a = 1; a += 2; return a; }
def t047() { a = 10; a += 2 * 3; return a; }
def t048() { a = 10; a -= 3; return a; }
def t049() { a = 3; a *= 4; return a; }
def t050() { a = 20; a /= 3; return a; }
def t051() { a = 20; a %= 3; return a; }
def t052() { return 7/2; }
def t053() { return (0-7)/2; }
def t054() { return 7/(0-2); }
def t055() { return (0-7)/(0-2); }
def t056() { return 7%2; }
def t057() { return (0-7)%2; }
def t058() { return 7%(0-2); }
def t059() { return (0-7)%(0-2); }
def t060() { return (0-6)/2; }
def t061() { return (0-6)%2; }
def t062() { return 6/(0-2); }
def t063() { return 6%(0-2); }
def t064() { return (0-7)/2*2 + (0-7)%2; }
def t065() { return 7/(0-2)*(0-2) + 7%(0-2); }
def t066() { a = 0-7; a /= 2; return a; }
def t067() { a = 0-7; a %= 2; return a; }
def t068() { return (0-6)/(0-2); }
def t069() { return (0-6)%(0-2); }
def t070() { return true; }
def t071() { return false; }
def t072() { return T; }
def t073() { return F; }
def t074() { return !true; }
def t075() { return !F; }
def t076() { return true && false; }
def t077() { return T || F; }
def t078() { return true == T; }
def t079() { return false != T; }
def t080() { return true && (1 < 2); }
def t081() { return true and false; }
def t082() { return true or false; }
def t083() { return false or true and false; }
def t084() { return true or false and false; }
def t085() { return not true; }
def t086() { return not false and false; }
def t087() { return not not true; }
def t088() { return !false and not false; }
def t089() { return true && false or not false; }
def t090() { return not 1 == 2; }
def t091() { return 0 and 10 % 0; }
def t092() { return 1 or 10 % 0; }
def t093() { return 2 ** 10; }
def t094() { return 2 ** 3 ** 2; }
def t095() { return -2 ** 2; }
def t096() { return (-2) ** 3; }
def t097() { return 2 ** 0; }
def t098() { return 0 ** 0; }
def t099() { return 0 ** 5; }
def t100() { return 2 ** 64; }
def t101() { return 2 * 3 ** 2; }
def t102() { e = 0 - 3; return 5 ** e; }
def t103() { x = 3; x **= 4; return x; }
def t104() { a = 3; b = 5; return a ** b; }
def t105() { a: inf = INF; r = 0; if (a + 5 == INF) { r = r + 1; } if (a - 5 == INF) { r = r + 2; } if (5 - a == -INF) { r = r + 4; } if (-a + 5 == -INF) { r = r + 8; } b: inf = 4611686018427387903; if (b + b == INF) { r = r + 16; } if (b + 1 == INF) { r = r + 32; } c: inf = 7; if (c + 1 == 8) { r = r + 64; } return r; }
def t106() { r = 0; if (INF * 2 == INF) { r = r + 1; } if (INF * -2 == -INF) { r = r + 2; } if (INF * INF == INF) { r = r + 4; } if (-INF * INF == -INF) { r = r + 8; } if (INF / 2 == INF) { r = r + 16; } if (INF / -2 == -INF) { r = r + 32; } if (5 / INF == 0) { r = r + 64; } if (5 % INF == 5) { r = r + 128; } if (INF % 3 == 1) { r = r + 256; } a: inf = 7; if (a / 2 == 3) { r = r + 512; } if (a % 2 == 1) { r = r + 1024; } if (a * 3 == 21) { r = r + 2048; } return r; }
def addinf(x: inf, y: int) -> inf { return x + y; }
def t107() { r = 0; v: inf = 42; if (v == 42) { r = r + 1; } if (addinf(10, 5) == 15) { r = r + 2; } if (addinf(INF, 5) == INF) { r = r + 4; } w: inf = 9223372036854775807; if (w == INF) { r = r + 8; } z: inf = -9223372036854775807; if (z == -INF) { r = r + 16; } if (int(INF) == 4611686018427387904) { r = r + 32; } if (int(-INF) == -4611686018427387904) { r = r + 64; } q = inf(5); if (q + 1 == 6) { r = r + 128; } return r; }
def t108() { r = 0; if (min(INF, 3) == 3) { r = r + 1; } if (max(-INF, 3) == 3) { r = r + 2; } if (min(3, INF) == 3) { r = r + 4; } if (abs(-INF) == INF) { r = r + 8; } if (abs(INF) == INF) { r = r + 16; } a: inf = -7; if (abs(a) == 7) { r = r + 32; } if (INF > 4611686018427387903) { r = r + 64; } if (-INF < 0) { r = r + 128; } if (INF == INF) { r = r + 256; } if (INF != -INF) { r = r + 512; } return r; }
def t109() { x: inf = 10; x += 5; r = 0; if (x == 15) { r = r + 1; } x += INF; if (x == INF) { r = r + 2; } x -= 5; if (x == INF) { r = r + 4; } x *= 2; if (x == INF) { r = r + 8; } x = 100; x /= 3; if (x == 33) { r = r + 16; } x %= 7; if (x == 5) { r = r + 32; } return r; }
def t110() { n = 5; dp = [INF] * (n + 1); dp[0] = 0; i = 1; while (i <= n) { j = 0; while (j < i) { dp[i] = min(dp[i], dp[j] + i); j = j + 1; } i = i + 1; } return int(dp[n]); }

def mark(n) {
    print_int(n); putchar(10); fflush(0);
    return 0;
}

# 番号を出してから呼ぶので、異常終了しても直前の番号でテストが分かる
def run_tests(tests: [(int, fn() -> int, int)]) -> int {
    fails = 0;
    for num, test, want in tests {
        mark(num);
        got = test();
        if (got != want) {
            eprint(f"FAIL {num}: got {got}, want {want}");
            fails += 1;
        }
    }
    return fails;
}

# 比較・論理演算のテストは bool を返すので表を分ける。番号が飛び飛びになるので
# .enum ではなく表に番号を持たせる
def run_bool_tests(tests: [(int, fn() -> bool, bool)]) -> int {
    fails = 0;
    for num, test, want in tests {
        mark(num);
        got = test();
        if (got != want) {
            eprint(f"FAIL {num}: got {got}, want {want}");
            fails += 1;
        }
    }
    return fails;
}

def main() {
    tests: [(int, fn() -> int, int)] = [
        (1, t001, -42), (2, t002, 300), (3, t003, 0), (4, t004, 1), (5, t005, 42),
        (6, t006, 254), (7, t007, 255), (8, t008, 21), (9, t009, 5), (10, t010, 10),
        (11, t011, 14), (12, t012, 20), (13, t013, 5), (14, t014, 3), (15, t015, 30),
        (16, t016, 10), (17, t017, 2), (18, t018, 5), (19, t019, 42), (20, t020, 5),
        (21, t021, 4), (24, t024, 0), (25, t025, 42), (40, t040, 1), (41, t041, 4),
        (42, t042, 2), (46, t046, 3), (47, t047, 16), (48, t048, 7), (49, t049, 12),
        (50, t050, 6), (51, t051, 2), (52, t052, 3), (53, t053, -4), (54, t054, -4),
        (55, t055, 3), (56, t056, 1), (57, t057, 1), (58, t058, -1), (59, t059, -1),
        (60, t060, -3), (61, t061, 0), (62, t062, -3), (63, t063, 0), (64, t064, -7),
        (65, t065, 7), (66, t066, -4), (67, t067, 1), (68, t068, 3), (69, t069, 0),
        (93, t093, 1024), (94, t094, 512), (95, t095, -4), (96, t096, -8),
        (97, t097, 1), (98, t098, 1), (99, t099, 0), (100, t100, 0), (101, t101, 18),
        (102, t102, 0), (103, t103, 81), (104, t104, 243), (105, t105, 127),
        (106, t106, 4095), (107, t107, 255), (108, t108, 1023), (109, t109, 63),
        (110, t110, 5)
    ];
    bool_tests: [(int, fn() -> bool, bool)] = [
        (22, t022, false), (23, t023, true), (26, t026, true), (27, t027, false),
        (28, t028, false), (29, t029, true), (30, t030, true), (31, t031, false),
        (32, t032, true), (33, t033, false), (34, t034, false), (35, t035, true),
        (36, t036, true), (37, t037, false), (38, t038, true), (39, t039, false),
        (43, t043, true), (44, t044, true), (45, t045, false), (70, t070, true),
        (71, t071, false), (72, t072, true), (73, t073, false), (74, t074, false),
        (75, t075, true), (76, t076, false), (77, t077, true), (78, t078, true),
        (79, t079, true), (80, t080, true), (81, t081, false), (82, t082, true),
        (83, t083, false), (84, t084, true), (85, t085, false), (86, t086, false),
        (87, t087, true), (88, t088, true), (89, t089, true), (90, t090, true),
        (91, t091, false), (92, t092, true)
    ];
    fails = run_tests(tests) + run_bool_tests(bool_tests);

    print_str("done"); putchar(10);
    return fails > 0;
}
