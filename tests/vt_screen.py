#!/usr/bin/env python3
"""Minimal VT emulator: enough of CUP/ED/EL/DECSTBM/DECSC/DECRC/LF to show
what a user would actually SEE from a captured byte stream. Used by
tests/mirror_render_test.sh to tell emitted bytes from visible text."""
import re
import sys

ROWS, COLS = 40, 100


class Screen:
    def __init__(self):
        self.buf = [[' '] * COLS for _ in range(ROWS)]
        self.r = 0
        self.c = 0
        self.top = 0
        self.bot = ROWS - 1
        self.saved = (0, 0)

    def scroll_up(self):
        del self.buf[self.top]
        self.buf.insert(self.bot, [' '] * COLS)

    def lf(self):
        if self.r == self.bot:
            self.scroll_up()
        elif self.r < ROWS - 1:
            self.r += 1

    def putc(self, ch):
        if self.c >= COLS:
            self.c = 0
            self.lf()
        self.buf[self.r][self.c] = ch
        self.c += 1

    def feed(self, s):
        i = 0
        n = len(s)
        while i < n:
            ch = s[i]
            if ch == '\x1b':
                if i + 1 < n and s[i + 1] == '7':
                    self.saved = (self.r, self.c); i += 2; continue
                if i + 1 < n and s[i + 1] == '8':
                    self.r, self.c = self.saved; i += 2; continue
                m = re.match(r'\x1b\[([0-9;?]*)([A-Za-z])', s[i:])
                if not m:
                    i += 1; continue
                params, cmd = m.group(1), m.group(2)
                nums = [int(x) for x in params.split(';') if x.isdigit()]
                if cmd == 'H':
                    self.r = (nums[0] - 1) if len(nums) > 0 else 0
                    self.c = (nums[1] - 1) if len(nums) > 1 else 0
                    self.r = max(0, min(ROWS - 1, self.r))
                    self.c = max(0, min(COLS - 1, self.c))
                elif cmd == 'J':
                    if nums and nums[0] == 2:
                        self.buf = [[' '] * COLS for _ in range(ROWS)]
                elif cmd == 'K':
                    self.buf[self.r] = [' '] * COLS
                elif cmd == 'r':
                    if len(nums) >= 2:
                        self.top, self.bot = nums[0] - 1, nums[1] - 1
                    else:
                        self.top, self.bot = 0, ROWS - 1
                i += m.end(); continue
            if ch == '\n':
                self.lf(); i += 1; continue
            if ch == '\r':
                self.c = 0; i += 1; continue
            if ch == '\t':
                self.c = min(COLS - 1, (self.c // 8 + 1) * 8); i += 1; continue
            if ord(ch) < 32:
                i += 1; continue
            self.putc(ch); i += 1
        return self

    def dump(self):
        out = []
        for idx, row in enumerate(self.buf):
            text = ''.join(row).rstrip()
            if text:
                out.append(f'{idx + 1:3d}| {text}')
        return '\n'.join(out)


data = open(sys.argv[1], 'rb').read().decode('utf-8', 'replace')
print(Screen().feed(data).dump())
