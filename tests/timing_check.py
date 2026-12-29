"""Signal an isolated timing miss only after checking all functional evidence."""


class TimingMiss(AssertionError):
    """The first argument is the JSON-serializable observation."""
