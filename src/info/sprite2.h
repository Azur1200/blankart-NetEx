// Make sure to be conscious of FF_FRAMEMASK and the fact sprite2 is stored as a UINT8 whenever you change this table.
// Since this is zero-based, there can be at most 128 different SPR2_'s without changing that.

// Kart
_(STIN) _(STIL) _(STIR) // Still
_(STGL) _(STGR) // Still (glance back)
_(STLL) _(STLR) // Still (look back)

_(SLWN) _(SLWL) _(SLWR) // Slow driving
_(SLGL) _(SLGR) // Slow (glance back)
_(SLLL) _(SLLR) // Slow (look back)

_(FSTN) _(FSTL) _(FSTR) // Fast driving
_(FSGL) _(FSGR) // Fast (glance back)
_(FSLL) _(FSLR) // Fast (look back)

_(DRLN) _(DRLO) _(DRLI) // Drifting left
_(DRRN) _(DRRO) _(DRRI) // Drifting right

_(SPIN) // Spinout
_(DEAD) // Dead

// Sadd.
_(BSTN) _(BSTL) _(BSTR) // Still
_(BTGL) _(BTGR) // Still (glance back)
_(BTLL) _(BTLR) // Still (look back)

_(BSLN) _(BSLL) _(BSLR) // Slow driving
_(BSGL) _(BSGR) // Slow (glance back)
_(BSLL) _(BSLR) // Slow (look back)

_(BFSN) _(BFSL) _(BFSR) // Fast driving
_(BFGL) _(BFGR) // Fast (glance back)
_(BFLL) _(BFLR) // Fast (look back)

_(BDLN) _(BDLO) _(BDLI) // Drifting left
_(BDRN) _(BDRO) _(BDRI) // Drifting right

_(BSPN) // Spinout
_(BDED) // Dead

// Stand
_(RSTN) _(RSTL) _(RSTR) // Still
_(RTGL) _(RTGR) // Still (glance back)
_(RTLL) _(RTLR) // Still (look back)

_(RSLN) _(RSLL) _(RSLR) // Slow driving
_(RSGL) _(RSGR) // Slow (glance back)
_(RSLL) _(RSLR) // Slow (look back)

_(RFSN) _(RFSL) _(RFSR) // Fast driving
_(RFGL) _(RFGR) // Fast (glance back)
_(RFLL) _(RFLR) // Fast (look back)

_(RDLN) _(RDLO) _(RDLI) // Drifting left
_(RDRN) _(RDRO) _(RDRI) // Drifting right

_(RSPN) // Spinout
_(RDED) // Dead

// Common
_(_DNF) // DNF (never shows up when skin uses old death anim)

_(SIGN) // Finish signpost
_(XTRA) // Three Faces of Darkness

_(PCSS) // CSS Idle
_(PSEL) // CSS Select

_(KART) // Extra frames from (v1) Kart skins (includes the pre-squished squish sprite)
