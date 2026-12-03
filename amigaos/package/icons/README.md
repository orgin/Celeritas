# Archive icons

OS 4.1 style icons, 64x64 true colour with normal and selected pictures, saved by
AmigaOS 4's icon.library (PutIconTagList) from the pictures in `pictures/`:

| File | Type | Picture | Settings |
|---|---|---|---|
| `Celeritas.info` | drawer | stock def_drawer + the Celeritas mark (orange double chevron with speed streaks) | also suits the installed SYS:Celeritas drawer |
| `Install.info` | project | drive with a green arrow (the common Install picture) | SYS:Utilities/Installer; APPNAME=Celeritas, MINUSER=AVERAGE, LOGFILE=T:Celeritas-install.log |
| `Celeritas.guide.info` | project | guide page with the Celeritas mark | SYS:Utilities/MultiView, no tool types |

No icon positions are stored (NO_ICON_POSITION). Stack sizes and the drawer window are the
same as in the earlier placeholder icons.

`pictures/NAME.png` and `pictures/NAME.sel.png` are the source pictures (64x64 RGBA). The
selected pictures are made the way the stock OS 4.1 icons are (each channel 84 darker, gold
glow around the outline) and are used as they are. The drawer is built on the stock
def_drawer picture, which Amiga programs commonly reuse.
