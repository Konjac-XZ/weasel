# Frozen IPC style fixture

`style-0.17.4.archive` was generated using the unmodified
`include/WeaselIPCData.h` from Weasel tag `0.17.4` and Boost 1.84's wide text
archive. Only ASCII characters occur in this fixture; they are stored as UTF-8.
The archive's final newline is omitted.
`style-0.17.4-vertical.archive` is generated the same way, additionally setting
`layout_type = LAYOUT_VERTICAL_TEXT` (2). Fullscreen vertical-text (5) must use
this safe legacy fallback and be restored only through `style_ext.layout_type`.

The legacy `UIStyle` has its default values except:

- `font_face = L"Legacy Test Font"`
- `min_width = 311`, `max_width = 777`, `border = 3`
- `baseline = 4`, `linespacing = 5`

The test compares newly serialized styles with this frozen wire representation,
and parses it through the production client. New style fields belong in the
separate `style_ext` action, which old clients can ignore. They must not be
inserted into the unversioned legacy archive.
