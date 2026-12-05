/* cpubench drawers: opens and closes ten Workbench drawers ten times */
ADDRESS WORKBENCH
OPTIONS FAILAT 21
d.1 = 'SYS:'; d.2 = 'SYS:Prefs'; d.3 = 'SYS:Utilities'; d.4 = 'SYS:System'; d.5 = 'SYS:Prefs/Presets'
d.6 = 'Work:'; d.7 = 'SYS:Tools'; d.8 = 'SYS:Devs'; d.9 = 'SYS:Libs'; d.10 = 'SYS:Fonts'
DO r = 1 TO 10
  DO i = 1 TO 10
    'WINDOW "'d.i'" OPEN'
  END
  DO i = 1 TO 10
    'WINDOW "'d.i'" CLOSE'
  END
END
