"""Errors used by the build database creator."""

from __future__ import annotations


class BdcError(Exception):
    """Base class for expected failures."""


class UsageError(BdcError):
    """The command line was wrong."""


class StepError(BdcError):
    """A generation step failed."""


class BusyError(BdcError):
    """Another bdc process holds the workspace lock."""
