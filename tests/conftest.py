import pytest

from mcp_server import playback_diagnostics


@pytest.fixture(autouse=True)
def isolate_playback_diagnostic_history(monkeypatch):
    # Synthetic calls must not overwrite a real host's private incident history.
    monkeypatch.setattr(playback_diagnostics, "ring", playback_diagnostics.DiagnosticRing())
