"""tickforge from Python: the C++ replay and bot market, returning NumPy arrays.

Build the extension first (it lands next to this file):

    cmake -S . -B build-py -G Ninja -DTICKFORGE_PYTHON=ON -DPython_EXECUTABLE=.venv/bin/python
    cmake --build build-py --target _tickforge
"""
from ._tickforge import agent_market, book_series, trades

__all__ = ["agent_market", "book_series", "trades"]
