fastsaveload
============

.. dfhack-tool::
    :summary: Run the frame limiter uncapped while the game saves or loads.
    :tags: fort adventure embark auto fps

DF saves and loads run as staged state machines on the simulation thread:
each stage performs its work in a single logic call and then waits for the
next sim frame grant. Grants arrive at the configured FPS cap
(``FPS_CAP`` in ``init.txt``, 100 by default), so a save or load can never
complete faster than *number of stages / fps cap* seconds, regardless of
how fast the work itself could run. This shows up most painfully in the
unit offload stage, which processes one offloaded unit per frame, and in
the mod-scan stage of loading, which processes one mod per frame.

When enabled, ``fastsaveload`` temporarily bypasses the frame limiter
while such staged, non-interactive work is in progress:

- the "saving game" and "loading game" screens,
- the region-adoption and post-retire cleanup screens,
- the in-game autosave and the post-save unit offload pass.

Interactive screens (title, embark setup, legends, normal play) are never
uncapped, so the FPS limiter still applies during gameplay and the game
does not fast-forward.

Usage
-----

::

    enable fastsaveload
    fastsaveload [status]
    disable fastsaveload
