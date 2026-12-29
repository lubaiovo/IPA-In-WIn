"""Version 1, byte mode QR reference for the Offline fixture. No imaging dependencies."""


def matrix(mask):
    # 16 data codewords and 10 error correction codewords at level M.
    bits = "010000000111" + "".join(f"{x:08b}" for x in b"Offline") + "0000"
    words = [int(bits[i:i+8], 2) for i in range(0, len(bits), 8)] + [236, 17] * 3 + [236]

    def mul(x, y):
        product = 0
        while y:
            if y & 1:
                product ^= x
            x = (x << 1) ^ (285 if x & 128 else 0)
            y >>= 1
        return product

    parity = [0] * 10
    for word in words:
        lead = word ^ parity.pop(0)
        parity.append(0)
        for i, coefficient in enumerate([216, 194, 159, 111, 199, 94, 95, 113, 157, 193]):
            parity[i] ^= mul(lead, coefficient)
    stream = iter(int(bit) for x in words + parity for bit in f"{x:08b}")
    grid = [[None] * 21 for _ in range(21)]
    for y in range(21):
        for x in range(21):
            if x == 6 or y == 6:
                grid[y][x] = 1 - (x + y) % 2
            for cx, cy in [(3, 3), (17, 3), (3, 17)]:
                d = max(abs(x - cx), abs(y - cy))
                if d <= 4:
                    grid[y][x] = int(d not in (2, 4))
    remainder = mask
    for _ in range(10):
        remainder = (remainder << 1) ^ (0x537 if remainder & 512 else 0)
    fmt = ((mask << 10) | remainder) ^ 0x5412
    for i in range(15):
        v = (fmt >> i) & 1
        if i < 8:
            grid[i + (i >= 6)][8] = v
            grid[8][20 - i] = v
        else:
            grid[8][15 - i - (i >= 9)] = v
            grid[i + 6][8] = v
    grid[13][8] = 1
    for col, right in enumerate([20, 18, 16, 14, 12, 10, 8, 5, 3, 1]):
        for y in (range(21) if col % 2 else reversed(range(21))):
            for x in (right, right - 1):
                if grid[y][x] is not None:
                    continue
                p = x * y
                m = [(x + y) % 2, y % 2, x % 3, (x + y) % 3, (y // 2 + x // 3) % 2,
                     p % 2 + p % 3, (p % 2 + p % 3) % 2, ((x + y) % 2 + p % 3) % 2][mask]
                grid[y][x] = next(stream) ^ (m == 0)
    assert next(stream, None) is None
    return grid


def pixels(mask, canvas):
    grid = matrix(mask)
    size, pad = (480, 70) if canvas else (230, 10)
    rows = [bytes([255]) * size] * size
    for i, row in enumerate(grid):
        data = bytes([255]) * pad + b"".join(bytes([255 * (1 - v)]) * 10 for v in row)
        rows[pad + i * 10:pad + i * 10 + 10] = [data.ljust(size, b"\xff")] * 10
    return b"".join(rows)
