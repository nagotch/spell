# ABC489C 型: n 個の点と q 個の問い合わせをまとめて座標圧縮する。
# 座標順に並べ、同じ座標では点を問い合わせより先に置く。
>>n q where(1 <= n <= 2e5 && 1 <= q <= 2e5)
>>points[n]
>>queries[q]
stride = n + q + 1
keys = [0; n + q]
for i in n:
    keys[i] = points[i] * stride + i
for i in q:
    keys[n + i] = queries[i] * stride + n + i
keys.sort()

# 問い合わせ位置までの点の個数を累積和から求める。
marked = [0; n + q]
for i in n + q:
    if keys[i] % stride < n:
        marked[i] = 1
prefix = marked.cumsum()
answers = [0; q]
for i in n + q:
    id = keys[i] % stride - n
    if id >= 0:
        answers[id] = prefix[i]
<<answers
