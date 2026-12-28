SKINS
=====

A skin is a folder in here holding a skin.xml and some PNG images. It is the
same format NintendoSpy, RetroSpy and EmSpy use, so their skins and skin
editors work.

Use one in OBS with a Browser source pointed at

    http://127.0.0.1:8777/skin/<folder name>

and the source's width and height set to the size of the skin's background
image (the page scales the skin to fit whatever size you give it).
http://127.0.0.1:8777/skins lists every skin found.


MAKING YOUR OWN, THE QUICK WAY
------------------------------
1. Copy the "outline" folder and rename the copy, e.g. "mine".
2. Open its PNGs in any image editor and repaint them. Keep each file's size
   and name and you never have to touch skin.xml.
       background.png   everything at rest; transparent where the game shows
       a.png, b.png ... what appears while that button is held
       dpad_up.png ...  one image per d-pad direction
       stick_l.png      the stick, which moves; stick_l_click.png while clicked
       zl_pull.png      revealed left to right as the trigger is pulled
3. Refresh the browser source (or reload http://127.0.0.1:8777/skin/mine).
   Images are re-read every time, so there is nothing to restart.

To move or resize something, edit its x / y / width / height in skin.xml.
Positions are in pixels of the background image, from its top-left corner.


USING A SKIN MADE FOR NINTENDOSPY / RETROSPY / EMSPY
----------------------------------------------------
Drop its folder in here. Names from other controllers are translated:

    start -> plus      select -> minus     z -> zr
    lstick_x / lstick_y, stick_x / stick_y -> left stick
    cstick_x / cstick_y, rstick_x / rstick_y -> right stick
    trig_l / trig_r -> ZL / ZR analog pull

To change or add a translation, edit BUTTON_ALIAS / AXIS_ALIAS at the top of
the script in skin.html.

If the skin's background is drawn on black, add ?key=black to the URL and the
black becomes transparent:

    http://127.0.0.1:8777/skin/EM_Tron_SNES?key=black


NAMES
-----
Buttons:  a b x y   up down left right   l r zl zr   minus plus home capture
          ls rs (stick clicks)   gl gr (grip buttons)
Axes:     lx ly rx ry (sticks, -1..1)   lt rt (triggers, 0..1)


SKIN.XML REFERENCE
------------------
<background name="Default" image="background.png" />
    The canvas takes this image's size. Several may be listed; pick one with
    ?background=Name in the URL. The first is the default.

<button name="a" image="a.png" x="10" y="20" width="60" height="60" />
    Shown while the button is held. width / height are optional.
    A name like "up+left" is shown only while every button in it is held.
    List it after the single ones so it draws over them.
    lit="a_lit.png" names a mask of the button's letter (white where the
    letter is). While the button is held the overlay fills that shape with the
    skin's lit colour: <skin ... lit="#ecbe5c">, or ?lit=ffffff in the URL,
    or ?lit=none for no lit letters.

<stick xname="lx" yname="ly" image="stick_l.png" x="100" y="200"
       xrange="48" yrange="48" clickname="ls" clickimage="stick_l_click.png" />
    Moves up to xrange / yrange pixels from x, y. clickname / clickimage are
    optional: the image swaps while that button is held.

<analog name="lt" image="zl_pull.png" x="28" y="12" direction="right" />
    Reveals the image in proportion to the axis. direction is the way the
    reveal grows: right, left, up or down. reverse="true" inverts it.

<rangebutton name="lx" image="left.png" x="0" y="0" from="-1" to="-0.5" />
    Shown while the axis is between from and to.

<detail image="logo.png" x="0" y="0" />
    Always shown, drawn in file order. hide="up down left right" hides it
    while any of those buttons is held.

TEXT LABELS
-----------
Add ?labels=1 to the URL and each button gets its name drawn on it (A, B, ZL,
HOME ...), sized to fit and edged in black so it reads on any image. Leave it
off the URL and the skin is plain again, so the same skin does both.

    <skin ... labels="true">             labels on unless the URL says ?labels=0
    <skin ... labelcolor="#ffe066">      label colour for this skin
    <button name="a" ... label="JUMP" /> your own text on one button
    <button name="a" ... label="" />     no label on this one

The d-pad and sticks get a label only if you give them one with label="...".

PRESS HISTORY STRIP (the "ticker" skins)
----------------------------------------
A skin can have a strip where every press appears at the left, drifts right,
slows down and blends into the ones ahead of it, then carries on off the end
of the strip, fading as it leaves. "ticker" and "ticker-color" are two sticks
plus such a strip; copy one to make your own.

The settings worth playing with can be tried straight from the URL, then
written into the skin's <history> line once you like them:

    ?speed=360    how fast a press sets off, in skin pixels a second.
                  Lower is calmer.
    ?slow=0.45    how much of that speed is left by the end of the strip.
                  1 never slows; 0.2 slows a lot, so presses bunch up more
                  and take longer to leave.
    ?width=808    how wide the strip is, in skin pixels. Wider holds more
                  presses.
    ?icons=0.75   how big the presses are drawn: 1 is the skin's own size,
                  0.75 three quarters of it. Spacing follows along.
    ?stack=70     how much of each press stays solid once they run into each
                  other. Larger spreads them out; smaller packs them tighter.
    ?endfade=150  how many pixels at the end of the strip dissolve to
                  nothing. 0 for a hard edge.
    ?life=2       optional: also fade a press out after this many seconds,
                  wherever it has got to.

    e.g.  http://127.0.0.1:8777/skin/ticker-color?speed=250&slow=0.6&width=1400

How they fit together: a press never stops. It starts at speed, eases down to
slow x speed by the end of the strip, and leaves at that pace, dissolving
across the last endfade pixels. Because presses ahead are moving slower, later
ones catch them up; where one overlaps the one ahead, it fades out across the
overlap, so they blend into each other instead of one covering the next. How
long a press is on screen is set by speed, slow and width together: with the
defaults, a little over three seconds.

Changing the width changes the canvas size. The page's tab title shows the
current size, e.g. "ticker (1864 x 220)": give the OBS Browser source that
width and height, or any size with the same proportions.

<history x="464" y="0" width="808" height="220" speed="360" slow="0.45"
         stack="70" endfade="150" fadein="0.08" gap="10" />
    x, y, width, height   where the strip is
    fadein                seconds
    gap                   pixels kept between presses that land together
    icons="0.75"          optional: draw the presses at this fraction of their size
    life, fadeout         optional, seconds: fade out by age as well
    edge="true"           optional: a dark rim around each press

<icon name="a" image="a.png" width="120" height="120" label="A" />
    What a press of that button looks like in the strip. It is not drawn
    anywhere else. width / height and label are optional, as on <button>.
    A button with no <icon> uses its <button> image; a stick click uses the
    stick's clickimage.

<skin ... labeledge="none">
    Labels without the black edge, for dark text on light icons.

Only presses are shown, once each: holding a button does not repeat it, and
stick movement and trigger pull are not presses.

URL options for any skin:  ?background=Name   ?key=black   ?flipy=1
                           ?labels=1   ?labelcolor=ffffff   ?lit=ffffff
                           ?speed=360  ?slow=0.45  ?width=808  ?stack=70
                           ?endfade=150  ?life=2   (history strip)
