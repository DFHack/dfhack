stocks
======

.. dfhack-tool::
    :summary: Enhanced fortress stock management interface.
    :tags: fort items interface

The `stocks` plugin provides a searchable, sortable, and filterable
interface for all of the items in your fort. You can use it to find and
take action on items that are difficult to reach in the vanilla stocks
screen.

Launch the interface in any of these ways:

* Run ``stocks`` or ``stocks show`` on the DFHack command line (or via
  `gui/launcher`).
* Click the "DFHack stocks" button (or press :kbd:`Shift`-:kbd:`S`) on the
  vanilla stocks screen.
* Click the "Show inventory" button (or press :kbd:`i`) on a selected
  stockpile to see just that stockpile's contents.

The item list shows each item (or group of identical items) along with
the total value and a column of flag glyphs::

    J:in job  X:rotten  O:owned  F:forbidden  D:dump  R:on fire  M:melt
    H:hidden  I:inventory  C:caged  T:trade  S:stockpile

You can search the list by item name, type, quality, wear level, or any
of the flag keywords shown in the legend, and sort the results by amount,
value, name, type, or quality. The sidebar offers additional filters for
flagged items, containment, stockpile membership, quality range, and wear.
Every filter and option in the interface has its own keyboard shortcut,
shown next to its label.

Actions can be applied to the selected item group or, if "Apply actions
to all" is enabled, to every group that matches the current filters:

* :kbd:`Shift`-:kbd:`Z`: zoom the map to the selected item
* :kbd:`Shift`-:kbd:`F`: forbid or reclaim (unforbid)
* :kbd:`Shift`-:kbd:`D`: mark or unmark for dumping
* :kbd:`Shift`-:kbd:`M`: mark or unmark for melting
* :kbd:`Shift`-:kbd:`T`: mark or unmark for trade at the trade depot
  (requires a usable depot)
* :kbd:`Shift`-:kbd:`H`: hide or unhide
* :kbd:`Ctrl`-:kbd:`W`: refresh the list

Usage
-----

::

    stocks
    stocks show

The plugin also adds productivity hotkeys to the vanilla stocks screen:
:kbd:`Ctrl`-:kbd:`X` toggles all item categories between expanded and
collapsed, :kbd:`Ctrl`-:kbd:`Z` expands all categories, and
:kbd:`Ctrl`-:kbd:`E` removes categories with no items.
