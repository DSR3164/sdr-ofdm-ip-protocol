from .term import BOLD, CYAN

_JOINS = {"down": "┬", "cross": "┼", "up": "┴"}


class Report:
    """Таблица в рамке: ширины колонок задаются один раз."""

    def __init__(self, widths, style):
        self.widths = widths
        self.c = style
        self.inner = sum(w + 2 for w in widths) + len(widths) - 1
        self.out = []

    def _border(self, left, mid, right):
        return left + mid.join("─" * (w + 2) for w in self.widths) + right

    def top(self):
        self.out.append("┌" + "─" * self.inner + "┐")

    def bottom(self):
        self.out.append("└" + "─" * self.inner + "┘")

    def full_sep(self):
        self.out.append("├" + "─" * self.inner + "┤")

    def split(self, kind):
        self.out.append(self._border("├", _JOINS[kind], "┤"))

    def title(self, text):
        self.out.append("│" + self.c(f"{text:^{self.inner}}", BOLD, CYAN) + "│")

    def row(self, cells):
        """cells: [(text, codes_tuple, align)]"""
        parts = []
        for (text, codes, align), w in zip(cells, self.widths):
            parts.append(" " + self.c(f"{text:{align}{w}}", *codes) + " ")
        self.out.append("│" + "│".join(parts) + "│")

    def header(self, labels):
        self.row([(h, (BOLD,), "^") for h in labels])

    def line(self, *segments):
        """segments: (text, codes_tuple); строка на всю ширину рамки."""
        plain = sum(len(t) for t, _ in segments)
        body = "".join(self.c(t, *codes) for t, codes in segments)
        self.out.append("│ " + body + " " * max(0, self.inner - 2 - plain) + " │")

    def render(self):
        print()
        print("\n".join(self.out))