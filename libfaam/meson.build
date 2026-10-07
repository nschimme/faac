# Meson build file for libfaam

libfaam_sources = files(
  'demux.c',
  'mux.c',
  'metadata.c',
  'faam_util.c',
  'tag.c',
  'chapter.c',
  'atom_patch.c',
)

libfaam_headers = files(
  '../include/faam.h',
)

libfaam_inc = include_directories('../include', '../common')

faam_args = []
if get_option('muxer-video')
    faam_args += ['-DFAAM_MUXER_VIDEO=1']
endif
if get_option('muxer-fragmented')
    faam_args += ['-DFAAM_MUXER_FRAGMENTED=1']
endif

ffunc_args = []
if cc.has_argument('-ffunction-sections')
    ffunc_args += ['-ffunction-sections', '-fdata-sections']
endif

# Static only: measured smaller than one shared copy for both the encoder and
# decoder deployments, since LTO and dead-stripping keep just what each
# consumer uses.
libfaam_lib = static_library(
  'faam',
  libfaam_sources,
  include_directories: libfaam_inc,
  c_args: ffunc_args + faam_args,
  gnu_symbol_visibility: 'hidden',
  install: true,
)

libfaam_dep = declare_dependency(
  include_directories: libfaam_inc,
  link_with: libfaam_lib,
)

install_headers(libfaam_headers)

pkg = import('pkgconfig')
pkg.generate(
  libfaam_lib,
  name: 'faam',
  description: 'Freeware Advanced Audio & Video Muxer Library',
  version: '1.0.0',
)
