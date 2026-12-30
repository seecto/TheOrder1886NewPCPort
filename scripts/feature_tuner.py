#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A small panel that changes the ray-traced ambient occlusion while the game runs.

It writes "name value" lines to the file the game was started with (ORDER1886_RT_TUNING);
the game reads it a few times a second. F8 in the game still works.

    python feature_tuner.py <tuning file>
"""
import json
import os
import sys
import tkinter as tk
from pathlib import Path

from order1886_live import AO_PRESETS as PRESETS, AO_SETTINGS as SETTINGS

BACK, PANEL, GOLD, TEXT, MUTED = '#0f1214', '#181c1e', '#dfc57b', '#f2eee3', '#a8a59c'

def load(path):
    try:
        return {name: float(value) for name, value in
                (line.split() for line in path.read_text(encoding='ascii').splitlines())}
    except (OSError, ValueError):
        return {}


def save(path, values):
    """Whole file at once: the game never sees half of it."""
    part = path.with_name(path.name + '.part')
    part.write_text(''.join(f'{name} {value:g}\n' for name, value in values.items()), encoding='ascii')
    os.replace(part, path)


class Tuner(tk.Tk):
    def __init__(self, path):
        super().__init__()
        self.path = path
        saved = load(path)
        self.title('The Order: 1886 - live settings')
        self.configure(bg=BACK, padx=18, pady=14)
        self.attributes('-topmost', True)
        self.resizable(False, False)
        self.pending = None
        tk.Label(self, text='Ray-traced ambient occlusion', bg=BACK, fg=GOLD,
                 font=('Georgia', 15)).pack(anchor='w')
        tk.Label(self, text='Changes show in the game at once. F8 also switches it.', bg=BACK,
                 fg=MUTED, font=('Segoe UI', 9)).pack(anchor='w', pady=(0, 8))

        self.enabled = tk.IntVar(value=int(saved.get('ambient', 1)))
        tk.Checkbutton(self, text='Ambient occlusion on', variable=self.enabled, command=self.changed,
                       bg=BACK, fg=TEXT, selectcolor=PANEL, activebackground=BACK,
                       activeforeground=TEXT, font=('Segoe UI Semibold', 11)).pack(anchor='w')

        row = tk.Frame(self, bg=BACK)
        row.pack(anchor='w', pady=8)
        for name, values in PRESETS.items():
            tk.Button(row, text=name, command=lambda chosen=values: self.preset(chosen), bg=GOLD,
                      fg=BACK, activebackground=TEXT, relief='flat', padx=14,
                      font=('Segoe UI Semibold', 10)).pack(side='left', padx=(0, 8))

        self.values = {}
        for name, label, hint, low, high, step, default in SETTINGS:
            box = tk.Frame(self, bg=PANEL, padx=10, pady=4)
            box.pack(fill='x', pady=2)
            tk.Label(box, text=label, bg=PANEL, fg=TEXT, font=('Segoe UI Semibold', 10)).pack(anchor='w')
            tk.Label(box, text=hint, bg=PANEL, fg=MUTED, font=('Segoe UI', 8)).pack(anchor='w')
            value = tk.DoubleVar(value=min(max(saved.get(name, default), low), high))
            tk.Scale(box, variable=value, from_=low, to=high, resolution=step, orient='horizontal',
                     length=340, bg=PANEL, fg=GOLD, troughcolor=BACK, highlightthickness=0,
                     activebackground=GOLD, sliderrelief='flat',
                     command=lambda _: self.changed()).pack(fill='x')
            self.values[name] = value
        self.status = tk.Label(self, bg=BACK, fg=MUTED, font=('Segoe UI', 8), text=str(path))
        self.status.pack(anchor='w', pady=(8, 0))
        self.write()

    def preset(self, chosen):
        for name, _, _, _, _, _, default in SETTINGS:
            self.values[name].set(chosen.get(name, default))
        self.changed()

    def changed(self):
        if self.pending is None:
            self.pending = self.after(80, self.write)

    def write(self):
        self.pending = None
        values = {'ambient': self.enabled.get(),
                  **{name: value.get() for name, value in self.values.items()}}
        try:
            save(self.path, values)
        except OSError as error:  # the game may be reading it this instant
            self.status.configure(text=f'Retrying: {error.strerror}')
            self.changed()


def main(arguments):
    if len(arguments) != 1:
        print(json.dumps({'usage': 'feature_tuner.py <tuning file>'}))
        return 2
    Tuner(Path(arguments[0]).resolve()).mainloop()
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
