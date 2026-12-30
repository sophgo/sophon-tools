"""Tests for CV84X6 core affinity (1/2/4-core) and multi-chip TP/PP env generation."""

from __future__ import annotations

import pytest

from app.engine.cores import (
    build_cv84x6_env,
    check_core_list,
    check_multi_devices,
    check_multi_mode,
    check_pp_split,
    parse_core_list,
    parse_multi_devices,
    worker_cores,
)


def test_parse_and_check_core_list():
    assert parse_core_list("0,1") == (0, 1)
    assert parse_core_list("2,3") == (2, 3)
    assert parse_core_list("3") == (3,)
    assert parse_core_list("0,1,2,3") == (0, 1, 2, 3)
    assert check_core_list([0, 1]) == (0, 1)
    assert check_core_list(None) is None
    with pytest.raises(ValueError):
        check_core_list([0, 2])  # non-contiguous
    with pytest.raises(ValueError):
        check_core_list([0, 1, 2])  # 3 cores not supported
    with pytest.raises(ValueError):
        check_core_list([4])  # out of range 0..3


def test_multi_chip_validation():
    assert check_multi_mode(None) == "none"
    assert check_multi_mode("none") == "none"
    assert check_multi_mode("TP") == "tp"
    assert check_multi_mode("pp") == "pp"
    with pytest.raises(ValueError):
        check_multi_mode("invalid")

    assert parse_multi_devices("0,1") == (0, 1)
    assert check_multi_devices([0, 1], "tp") == (0, 1)
    assert check_multi_devices([0, 1, 2, 3], "pp") == (0, 1, 2, 3)
    with pytest.raises(ValueError):
        check_multi_devices([0], "tp")  # needs >= 2 devices

    assert check_pp_split("50,50") == "50,50"
    assert check_pp_split("") is None
    with pytest.raises(ValueError):
        check_pp_split("abc,50")


def test_build_cv84x6_env_never_sets_device_id_in_multi_mode():
    env_single = build_cv84x6_env(core_list=(2, 3), multi_mode="none", base_env={"CV84X6_DEVICE_ID": "0"})
    assert env_single["CV84X6_CORE_LIST"] == "2,3"
    assert "CV84X6_MULTI_MODE" not in env_single

    env_tp = build_cv84x6_env(
        core_list=(0, 1, 2, 3),
        multi_mode="tp",
        multi_devices=(0, 1),
        base_env={"CV84X6_DEVICE_ID": "0"},
    )
    assert env_tp["CV84X6_MULTI_MODE"] == "tp"
    assert env_tp["CV84X6_MULTI_DEVICES"] == "0,1"
    assert "CV84X6_DEVICE_ID" not in env_tp

    env_pp = build_cv84x6_env(
        multi_mode="pp",
        multi_devices=(0, 1),
        pp_split="45,55",
        base_env={"CV84X6_DEVICE_ID": "0"},
    )
    assert env_pp["CV84X6_MULTI_MODE"] == "pp"
    assert env_pp["CV84X6_MULTI_DEVICES"] == "0,1"
    assert env_pp["CV84X6_PP_SPLIT"] == "45,55"
    assert "CV84X6_DEVICE_ID" not in env_pp


def test_worker_cores_from_argv():
    assert worker_cores(["python", "-m", "app.engine.worker", "--core-list", "2,3"]) == (2, 3)
    assert worker_cores(["python", "-m", "app.engine.worker"]) is None
