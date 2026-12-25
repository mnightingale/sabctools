import pytest

import sabctools

FileWriter = sabctools.FileWriter


def writer_over_a_target(path):
    return FileWriter(target=FileWriter(path))


@pytest.fixture(params=["path", "target"])
def writer_kind(request, monkeypatch):
    """Run the test with sabctools.FileWriter(path) as given, and again as a FileWriter over a target"""
    if request.param == "target":
        monkeypatch.setattr(sabctools, "FileWriter", writer_over_a_target)
    return request.param
