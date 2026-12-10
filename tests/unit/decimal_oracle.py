"""Детерминированная сверка Decimal с независимой точной Fraction.

Никаких float, внешнего Интернета и зависимости от Python decimal context.
В production этот fixture не входит. Каждая строка — отдельный запрос
к C++ тестовому исполняемому файлу; сравниваем результат либо точный код.
"""
import random
import subprocess
import sys
from fractions import Fraction

MAX = 10**38 - 1


def format_value(coefficient, scale):
    if coefficient == 0:
        return "0"
    sign = "-" if coefficient < 0 else ""
    coefficient = abs(coefficient)
    while scale and coefficient % 10 == 0:
        coefficient //= 10
        scale -= 1
    if scale > 38 or coefficient > MAX:
        return "ERR:2"
    s = str(coefficient)
    if scale:
        s = s.zfill(scale + 1)
        s = s[:-scale] + "." + s[-scale:]
    return sign + s


def round_int(value, mode):
    neg = value < 0
    q, remainder = divmod(abs(value.numerator), value.denominator)
    d = value.denominator
    if remainder:
        if mode == 0:
            return None
        up = (mode == 2 or (mode == 3 and neg) or (mode == 4 and not neg)
              or (mode == 5 and 2 * remainder >= d)
              or (mode == 6 and (2 * remainder > d or (2 * remainder == d and q % 2))))
        q += bool(up)
    return -q if neg else q


def exact(value):
    # Для суммы/произведения конечных десятичных дробей denominator
    # состоит только из 2 и 5. Ищем наименьший scale до 38.
    scaled = value
    for s in range(39):
        if scaled.denominator == 1:
            return format_value(scaled.numerator, s)
        scaled *= 10
    return "ERR:2"


def oracle(op, a, b, scale, mode):
    x, y = Fraction(a), Fraction(b)
    if op == "add":
        return exact(x + y)
    if op == "sub":
        return exact(x - y)
    if op == "mul":
        return exact(x * y)
    if op == "div" and not y:
        return "ERR:4"
    if op == "step":
        if y <= 0:
            return "ERR:argument"
        n = round_int(x / y, mode)
        return "ERR:3" if n is None else exact(n * y)
    if op == "mulround":
        x *= y
    elif op == "div":
        x /= y
    n = round_int(x * 10**scale, mode)
    return "ERR:3" if n is None else format_value(n, scale)


def main():
    rng = random.Random(901234)
    cases = []
    boundaries = ["0", "1", "-1", "0.5", "-0.5", "1.025", "-1.025",
                  "0.05", str(MAX), str(-MAX), "0." + "0" * 37 + "1"]
    for _ in range(12000):
        values = []
        for _ in range(2):
            if rng.randrange(4) == 0:
                values.append(rng.choice(boundaries))
            else:
                digits = rng.randint(1, 38)
                n = rng.randrange(-(10**digits - 1), 10**digits)
                values.append(format_value(n, rng.randrange(39)))
        op = rng.choice(["add", "sub", "mul", "mulround", "div", "quant", "step"])
        scale = rng.choice([0, 1, 2, 8, 10, 18, 38, rng.randrange(39)])
        mode = rng.randrange(7)
        cases.append((op, *values, scale, mode))
    # Все знаки и ties на каждом режиме, не надеемся только на случайность.
    for a in boundaries:
        for b in boundaries:
            for mode in range(7):
                cases.append(("div", a, b, 2, mode))
                cases.append(("step", a, b, 0, mode))
    text = "".join(" ".join(map(str, case)) + "\n" for case in cases)
    run = subprocess.run([sys.argv[1], "--oracle"], input=text, text=True,
                         capture_output=True, timeout=90, check=True)
    actual = run.stdout.splitlines()
    if len(actual) != len(cases):
        raise RuntimeError(f"Expected {len(cases)} lines, got {len(actual)}")
    for case, got in zip(cases, actual):
        expected = oracle(*case)
        if got != expected:
            raise RuntimeError(f"{case}: expected {expected}, got {got}")
    print(f"Decimal Fraction oracle: {len(cases)} cases OK")


if __name__ == "__main__":
    main()
