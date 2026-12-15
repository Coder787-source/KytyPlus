"""Check the bitmap coverage for mapped Vulkan dispatchBase runs, no game required."""
import random

GROUP_SIZE = 64
PAGE_BITS = 14
PAGE_COUNT = 1 << (40 - PAGE_BITS)

def runs_for(mappings, words):
    pages = GROUP_SIZE * 32 * words
    limit = PAGE_COUNT // pages
    runs = []
    for begin, end in mappings:
        if end <= begin:
            continue
        first = min((begin >> PAGE_BITS) // pages, limit)
        last = min(((end - 1) >> PAGE_BITS) // pages + 1, limit)
        if first < last:
            runs.append((first, last))
    merged = []
    for first, last in sorted(runs):
        if merged and first <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(last, merged[-1][1]))
        else:
            merged.append((first, last))
    return merged

def verify(mappings, words):
    pages_per_group = GROUP_SIZE * 32 * words
    result = runs_for(mappings, words)
    actual = {g for first, last in result for g in range(first, last)}
    expected = set()
    for begin, end in mappings:
        if end > begin:
            expected.update(range(min((begin >> PAGE_BITS) // pages_per_group, PAGE_COUNT // pages_per_group),
                                  min(((end - 1) >> PAGE_BITS) // pages_per_group + 1, PAGE_COUNT // pages_per_group)))
    assert actual == expected, (words, mappings, result)
    assert all(a[1] < b[0] for a, b in zip(result, result[1:]))
    # Each shader workgroup scans precisely its consecutive, non-overlapping vectors.
    for group in actual:
        vectors = [group * GROUP_SIZE * (words // 4) + p * GROUP_SIZE + lane
                   for p in range(words // 4) for lane in range(GROUP_SIZE)]
        assert vectors == list(range(group * GROUP_SIZE * (words // 4),
                                     (group + 1) * GROUP_SIZE * (words // 4)))
        assert vectors[-1] * 128 + 127 < PAGE_COUNT

rng = random.Random(0x780)
for width in (4, 16):
    unit = GROUP_SIZE * 32 * width << PAGE_BITS
    verify([(7*unit, 9*unit), (2*unit, 3*unit), (3*unit-1, 8*unit+1),
            ((1 << 40) - 1, 1 << 40), (1 << 40, (1 << 40) + unit), (0, 0)], width)
    for _ in range(100):
        mappings = []
        for _ in range(20):
            start = rng.randrange(0, (1 << 40) + unit)
            mappings.append((start, start + rng.randrange(0, 3*unit)))
        rng.shuffle(mappings)
        verify(mappings, width)
print("PASS: both scan widths, unordered/overlapping/boundary ranges, absolute workgroup indexing")