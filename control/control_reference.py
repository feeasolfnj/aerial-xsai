# SPDX-License-Identifier: Apache-2.0
from math import isqrt


def gold_reference(seed, n):
    """Direct length-31 Gold shift recurrence, independent of device LUT."""
    if not 0 <= seed < 2**31:
        raise ValueError('Gold seed')
    x1 = [1]+[0]*30
    x2 = [(seed>>i)&1 for i in range(31)]
    for i in range(1600+n-31):
        x1.append(x1[i+3]^x1[i]);x2.append(x2[i+3]^x2[i+2]^x2[i+1]^x2[i])
    return [x1[1600+i]^x2[1600+i] for i in range(n)]


def largest_prime_below(n):
    for candidate in range(n - 1, 1, -1):
        if all(candidate % d for d in range(2, isqrt(candidate) + 1)):
            return candidate
    raise ValueError('no prime')
