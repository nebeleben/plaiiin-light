"""Arithmetic of clock_spread.py (no lamp needed)."""
import pytest

from clock_spread import offset_ms, best, spread, worst_offset


def test_offset_uses_the_middle_of_the_round_trip():
    # sent at 1000.000 s, answered at 1000.020 s, lamp says 1000015 ms -> +5 ms
    assert offset_ms(1000.000, 1000.020, 1000015) == pytest.approx(5.0)


def test_best_is_the_fastest_round_trip():
    samples = [(0.030, 12.0), (0.008, 4.0), (0.015, 7.0)]   # (rtt_s, offset_ms)
    assert best(samples) == (0.008, 4.0)


def test_spread_is_max_minus_min():
    assert spread({"a": 4.0, "b": -3.0, "c": 1.0}) == pytest.approx(7.0)


def test_worst_offset_is_the_signed_value_with_the_largest_magnitude():
    assert worst_offset([4.0, -73.2, 10.0]) == -73.2
    assert worst_offset([4.0, 73.2, -10.0]) == 73.2


def test_worst_offset_of_nothing_is_none():
    assert worst_offset([]) is None
