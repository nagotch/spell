# 範囲 r（l..r または l..=r）の中で pred が真になる最小の整数を返す二分探索。
#pred は範囲内で単調（false...false true...true）である前提。
# 昇順の範囲として扱い、l..r は [l, r)（l >= r なら空）、l..=r は [l, r]
# （l > r なら空）。範囲内に真が無い場合（空範囲を含む）は範囲外の番兵値
# （l..r なら r、l..=r なら r + 1）を返す。中点計算はビット演算で溢れを避ける
#[doc("""述語が真になる最小の整数を範囲内で二分探索する。

述語は偽から真へ単調に変わる必要がある。真がなければ半開区間の上端に当たる番兵値を返す。""")]
def first_true(r: Range, pred: fn(int) -> bool) -> int {
    lo = r.lo;
    hi = r.hi;
    ans = hi;
    if r.incl == 0 {
        if lo >= hi { return ans; }
        hi -= 1;
    } else {
        ans = hi +% 1;
        if lo > hi { return ans; }
    }
    while lo <= hi {
        mid = (lo & hi) + ((lo ^ hi) >> 1);
        if pred(mid) {
            ans = mid;
            if mid == lo { break; }
            hi = mid - 1;
        } else {
            if mid == hi { break; }
            lo = mid + 1;
        }
    }
    return ans;
}

# 範囲 r（l..r または l..=r）の中で pred が真になる最大の整数を返す二分探索。
#pred は範囲内で単調（true...true false...false）である前提。
# 昇順の範囲として扱い、l..r は [l, r)（l >= r なら空）、l..=r は [l, r]
# （l > r なら空）。範囲内に真が無い場合（空範囲を含む）は範囲外の番兵値
# l - 1 を返す。中点計算はビット演算で溢れを避ける
#[doc("""述語が真になる最大の整数を範囲内で二分探索する。

述語は真から偽へ単調に変わる必要がある。真がなければ下端の1つ前を返す。""")]
def last_true(r: Range, pred: fn(int) -> bool) -> int {
    lo = r.lo;
    hi = r.hi;
    ans = lo -% 1;
    if r.incl == 0 {
        if lo >= hi { return ans; }
        hi -= 1;
    } elif lo > hi {
        return ans;
    }
    while lo <= hi {
        mid = (lo & hi) + ((lo ^ hi) >> 1);
        if pred(mid) {
            ans = mid;
            if mid == hi { break; }
            lo = mid + 1;
        } else {
            if mid == lo { break; }
            hi = mid - 1;
        }
    }
    return ans;
}

