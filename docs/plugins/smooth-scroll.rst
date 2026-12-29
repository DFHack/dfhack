smooth-scroll
=============

.. dfhack-tool::
    :summary: Scroll the map smoothly instead of jumping.
    :tags: fort interface

While you hold a camera key in fort mode, the map moves in that direction at a
steady speed instead of jumping several tiles at a time. It stops at the next tile
when you let go. Hold two keys to scroll diagonally; hold :kbd:`Shift` for twice
the speed.

Only held camera keys scroll smoothly. Anything else that moves the camera, such as
following a unit, dragging the map or a click that jumps to a place, works as it does
without this plugin. So do DF's separate keys for diagonal camera moves, which are not
bound by default.

The plugin does nothing in text (ASCII) mode or in adventure mode. Creatures that
`smooth-movement` animates move along with the map.

Usage
-----

::

    enable smooth-scroll
    smooth-scroll [speed <tiles>]

``smooth-scroll`` shows how fast a held key moves the map; ``speed`` sets it, from 1
to 200 tiles per second. The default is 12. The speed is not saved; to keep it, add
the command to your ``dfhack-config/init/dfhack.init`` file.
