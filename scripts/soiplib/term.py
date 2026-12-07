import os

BOLD, DIM, RED, GREEN, YELLOW, CYAN = "1", "2", "31", "32", "33", "36"


class Style:
    def __init__(self, enabled=None):
        self.enabled = ("NO_COLOR" not in os.environ) if enabled is None else enabled

    def __call__(self, text, *codes):
        if not self.enabled or not codes:
            return text
        return f"\033[{';'.join(codes)}m{text}\033[0m"


def restore_tty():
    os.system("stty sane opost onlcr icrnl < /dev/tty 2>/dev/null || stty sane 2>/dev/null")