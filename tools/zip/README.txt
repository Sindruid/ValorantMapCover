Valorant Map Cover {version}
============================

An OBS filter that hides Valorant's minimap on your stream: a clean map (no teammates, no vision
cones; you stay), or all of it, so viewers can't use your stream to see where your team is. It finds
the minimap by itself and follows it if you change its size or position in Valorant's settings.

Needs: OBS Studio 33 or newer on Windows 10 or 11.

The easy way to install it is the installer from https://sindruid.com/streamtools/valorant-map-cover
This zip is for installing it by hand.


Install by hand
---------------
1. Close OBS.
2. Copy the mapcover folder from this zip into
       C:\ProgramData\obs-studio\plugins
   (Make the plugins folder if it isn't there. Windows may ask for permission: click Continue.)
   You should end up with C:\ProgramData\obs-studio\plugins\mapcover\mapcover.dll.
3. Open OBS. In the Tools menu, click "Valorant Map Cover: Settings". The page that opens adds the
   filter to the source that shows Valorant and has all its settings, with a live preview.

To update, close OBS and replace the mapcover folder with the new one. (Installed this way, the
settings page can't update it by itself: it tells you when there's a new version.)
To uninstall, close OBS and delete C:\ProgramData\obs-studio\plugins\mapcover. (Installed with the
installer, it uninstalls from the settings page instead: Uninstall, at the bottom.)


Good to know
------------
- The settings page saves as you go: there's no Save button.
- OBS's Settings, Hotkeys has "Valorant Map Cover: on / off" for turning every cover on or off.
- It works on any source that shows the whole game screen at 16:9: a Game Capture (best), a
  Window Capture (turn on Client Area), a Display Capture of the screen Valorant runs full screen
  on, a capture card, or a recording in a Media Source.
- The filter is also under that source's Filters, as "Valorant Map Cover". Its properties there
  have a button that opens the settings page.
- For the clean map, it downloads each map's minimap picture from valorant-api.com. It reads only
  the map's name from Valorant's log on your PC, and nothing from the log leaves your PC.


License
-------
See SOURCE.txt and LICENSE.txt.

Valorant Map Cover isn't made, endorsed or supported by Riot Games. Valorant is a trademark of
Riot Games, Inc.
