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

def check(got, expected) {
    if (got != expected) return 1;
    return 0;
}

def main() {
    fails = 0;

    mark(1); fails=fails+check(t001(), -42);
    mark(2); fails=fails+check(t002(), 300);
    mark(3); fails=fails+check(t003(), 0);
    mark(4); fails=fails+check(t004(), 1);
    mark(5); fails=fails+check(t005(), 42);
    mark(6); fails=fails+check(t006(), 254);
    mark(7); fails=fails+check(t007(), 255);
    mark(8); fails=fails+check(t008(), 21);
    mark(9); fails=fails+check(t009(), 5);
    mark(10); fails=fails+check(t010(), 10);
    mark(11); fails=fails+check(t011(), 14);
    mark(12); fails=fails+check(t012(), 20);
    mark(13); fails=fails+check(t013(), 5);
    mark(14); fails=fails+check(t014(), 3);
    mark(15); fails=fails+check(t015(), 30);
    mark(16); fails=fails+check(t016(), 10);
    mark(17); fails=fails+check(t017(), 2);
    mark(18); fails=fails+check(t018(), 5);
    mark(19); fails=fails+check(t019(), 42);
    mark(20); fails=fails+check(t020(), 5);
    mark(21); fails=fails+check(t021(), 4);
    mark(22); fails=fails+check(t022(), 0);
    mark(23); fails=fails+check(t023(), 1);
    mark(24); fails=fails+check(t024(), 0);
    mark(25); fails=fails+check(t025(), 42);
    mark(26); fails=fails+check(t026(), 1);
    mark(27); fails=fails+check(t027(), 0);
    mark(28); fails=fails+check(t028(), 0);
    mark(29); fails=fails+check(t029(), 1);
    mark(30); fails=fails+check(t030(), 1);
    mark(31); fails=fails+check(t031(), 0);
    mark(32); fails=fails+check(t032(), 1);
    mark(33); fails=fails+check(t033(), 0);
    mark(34); fails=fails+check(t034(), 0);
    mark(35); fails=fails+check(t035(), 1);
    mark(36); fails=fails+check(t036(), 1);
    mark(37); fails=fails+check(t037(), 0);
    mark(38); fails=fails+check(t038(), 1);
    mark(39); fails=fails+check(t039(), 1);
    mark(40); fails=fails+check(t040(), 1);
    mark(41); fails=fails+check(t041(), 4);
    mark(42); fails=fails+check(t042(), 2);
    mark(43); fails=fails+check(t043(), 1);
    mark(44); fails=fails+check(t044(), 1);
    mark(45); fails=fails+check(t045(), 0);
    mark(46); fails=fails+check(t046(), 3);
    mark(47); fails=fails+check(t047(), 16);
    mark(48); fails=fails+check(t048(), 7);
    mark(49); fails=fails+check(t049(), 12);
    mark(50); fails=fails+check(t050(), 6);
    mark(51); fails=fails+check(t051(), 2);
    mark(52); fails=fails+check(t052(), 3);
    mark(53); fails=fails+check(t053(), -4);
    mark(54); fails=fails+check(t054(), -4);
    mark(55); fails=fails+check(t055(), 3);
    mark(56); fails=fails+check(t056(), 1);
    mark(57); fails=fails+check(t057(), 1);
    mark(58); fails=fails+check(t058(), -1);
    mark(59); fails=fails+check(t059(), -1);
    mark(60); fails=fails+check(t060(), -3);
    mark(61); fails=fails+check(t061(), 0);
    mark(62); fails=fails+check(t062(), -3);
    mark(63); fails=fails+check(t063(), 0);
    mark(64); fails=fails+check(t064(), -7);
    mark(65); fails=fails+check(t065(), 7);
    mark(66); fails=fails+check(t066(), -4);
    mark(67); fails=fails+check(t067(), 1);
    mark(68); fails=fails+check(t068(), 3);
    mark(69); fails=fails+check(t069(), 0);
    mark(70); fails=fails+check(t070(), 1);
    mark(71); fails=fails+check(t071(), 0);
    mark(72); fails=fails+check(t072(), 1);
    mark(73); fails=fails+check(t073(), 0);
    mark(74); fails=fails+check(t074(), 0);
    mark(75); fails=fails+check(t075(), 1);
    mark(76); fails=fails+check(t076(), 0);
    mark(77); fails=fails+check(t077(), 1);
    mark(78); fails=fails+check(t078(), 1);
    mark(79); fails=fails+check(t079(), 1);
    mark(80); fails=fails+check(t080(), 1);
    mark(81); fails=fails+check(t081(), 0);
    mark(82); fails=fails+check(t082(), 1);
    mark(83); fails=fails+check(t083(), 0);
    mark(84); fails=fails+check(t084(), 1);
    mark(85); fails=fails+check(t085(), 0);
    mark(86); fails=fails+check(t086(), 0);
    mark(87); fails=fails+check(t087(), 1);
    mark(88); fails=fails+check(t088(), 1);
    mark(89); fails=fails+check(t089(), 1);
    mark(90); fails=fails+check(t090(), 0);
    mark(91); fails=fails+check(t091(), 0);
    mark(92); fails=fails+check(t092(), 1);
    mark(93); fails=fails+check(t093(), 1024);
    mark(94); fails=fails+check(t094(), 512);
    mark(95); fails=fails+check(t095(), -4);
    mark(96); fails=fails+check(t096(), -8);
    mark(97); fails=fails+check(t097(), 1);
    mark(98); fails=fails+check(t098(), 1);
    mark(99); fails=fails+check(t099(), 0);
    mark(100); fails=fails+check(t100(), 0);
    mark(101); fails=fails+check(t101(), 18);
    mark(102); fails=fails+check(t102(), 0);
    mark(103); fails=fails+check(t103(), 81);
    mark(104); fails=fails+check(t104(), 243);
    mark(105); fails=fails+check(t105(), 127);
    mark(106); fails=fails+check(t106(), 4095);
    mark(107); fails=fails+check(t107(), 255);
    mark(108); fails=fails+check(t108(), 1023);
    mark(109); fails=fails+check(t109(), 63);
    mark(110); fails=fails+check(t110(), 5);

    print_str("done"); putchar(10);
    return fails > 0;
}
