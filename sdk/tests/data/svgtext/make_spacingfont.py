# SPDX-License-Identifier: Apache-2.0
# Builds SonoreSpacing.ttf, the font images_test lays spaced-out text out in:
# written from nothing, as make_svgtext.py's are.
#
#   python make_spacingfont.py        (needs fontTools)
#
# Every glyph is one block, 100 units in from both ends of its advance, and
# no two of a height -- so an ink column's height says which glyph it is.
# What spacing letters one at a time would lose is in it: A and V kern, an
# acute has an anchor on e, f and i ligate, beh joins, and alef, bet and
# gimel are Hebrew.
import os

from fontTools.feaLib.builder import addOpenTypeFeaturesFromString
from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen

HERE = os.path.dirname(os.path.abspath(__file__))
# name: (character, advance, bottom, top)
GLYPHS = {
    '.notdef': (None, 500, 0, 50),
    'space': (0x20, 300, 0, 0),
    'nbsp': (0xA0, 300, 0, 0),
    'A': (0x41, 600, 0, 700),
    'V': (0x56, 600, 0, 650),
    'e': (0x65, 500, 0, 500),
    'f': (0x66, 400, 0, 600),
    'i': (0x69, 400, 0, 550),
    'f_i': (None, 700, 0, 750),
    'acute': (0x301, 0, 600, 700),
    'alef': (0x5D0, 500, 0, 450),
    'bet': (0x5D1, 500, 0, 400),
    'gimel': (0x5D2, 500, 0, 350),
    'beh': (0x628, 500, 0, 300),
    'beh.init': (None, 500, 0, 250),
    'beh.medi': (None, 500, 0, 200),
    'beh.fina': (None, 500, 0, 150),
}
FEATURES = '''
languagesystem DFLT dflt; languagesystem latn dflt; languagesystem hebr dflt; languagesystem arab dflt;
markClass acute <anchor 150 600> @TOP;
feature liga { sub f i by f_i; } liga;
feature init { sub beh by beh.init; } init;
feature medi { sub beh by beh.medi; } medi;
feature fina { sub beh by beh.fina; } fina;
feature kern { pos A V -200; pos V A -200; } kern;
feature mark { pos base e <anchor 250 600> mark @TOP; } mark;
'''

fb = FontBuilder(1000, isTTF=True)
fb.setupGlyphOrder(list(GLYPHS))
fb.setupCharacterMap({c: n for n, (c, _, _, _) in GLYPHS.items() if c})
glyphs, metrics = {}, {}
for name, (_, advance, bottom, top) in GLYPHS.items():
    pen = TTGlyphPen(None)
    left, right = (100, (advance or 300) - 100)
    if top:
        pen.moveTo((left, bottom))
        pen.lineTo((left, top))
        pen.lineTo((right, top))
        pen.lineTo((right, bottom))
        pen.closePath()
    glyphs[name] = pen.glyph()
    metrics[name] = (advance, left if top else 0)
fb.setupGlyf(glyphs)
fb.setupHorizontalMetrics(metrics)
fb.setupHorizontalHeader(ascent=900, descent=-200)
fb.setupNameTable({'familyName': 'Sonore Spacing', 'styleName': 'Regular', 'fullName': 'Sonore Spacing Regular',
                   'psName': 'SonoreSpacing-Regular', 'uniqueFontIdentifier': 'SonoreSpacing-1.000',
                   'version': 'Version 1.000'})
fb.setupOS2(sTypoAscender=900, sTypoDescender=-200, sTypoLineGap=0, usWinAscent=900, usWinDescent=200)
fb.setupPost()
addOpenTypeFeaturesFromString(fb.font, FEATURES)
fb.font['head'].created = fb.font['head'].modified = 0
fb.font.recalcTimestamp = False
fb.save(os.path.join(HERE, 'SonoreSpacing.ttf'))
