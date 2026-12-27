# Source shared across libfaac, libfaad and the frontends.
#
# Nothing here is built as a library of its own. The headers are
# included where needed, and codec_dep's sources (the FFT engine and the
# ISO/IEC 14496-3 SBR/SFB and 23003-3 USAC tables, non-copyrightable data) are
# compiled straight into each consumer so LTO and dead-code elimination drop
# whatever that library doesn't reference; this measures smaller than one
# shared copy even when both libraries are deployed.

common_inc = include_directories('.')

codec_lc_dep = declare_dependency(
    include_directories: common_inc,
    sources: files('fft.c', 'sfb_tables.c'),
)

codec_dep = declare_dependency(
    include_directories: common_inc,
    sources: files(
        'fft.c',
        'sbr_tables.c',
        'sfb_tables.c',
    ),
)

# On top of either one above, for a library that is built with USAC.
codec_usac_dep = declare_dependency(
    include_directories: common_inc,
    sources: files('usac_ac_tables.c', 'usac_lpd_tables.c'),
)

# The exact filter codebook; the encoder keeps a smaller copy of its own.
codec_usac_freq_dep = declare_dependency(
    sources: files('usac_lpd_freq.c'),
)

subdir('tests')
