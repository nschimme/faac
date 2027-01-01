# Unit tests; encoder tests reach libfaac only through the static archive.
if is_variable('libfaac_static')
    foreach t : ['chunking', 'float', 'frames', 'bitstream']
        test('test_unit_faac_' + t,
            executable('test_faac_' + t, 'test_faac_' + t + '.c',
                include_directories: ['..', '../..', '../../include'],
                link_with: libfaac_static,
                dependencies: [libm]))
    endforeach

    test('test_unit_faac_stereo',
        executable('test_faac_stereo', 'test_faac_stereo.c',
            include_directories: ['..', '../..', '../../include', '../../common'],
            c_args: common_args['c_args'] + ['-DFAAC_STATIC'],
            link_with: libfaac_static,
            dependencies: [libm]))

    test('test_unit_faac_stereo_noise',
        executable('test_faac_stereo_noise', 'test_faac_stereo_noise.c',
            include_directories: ['..', '../..', '../../include', '../../common'],
            c_args: common_args['c_args'] + ['-DFAAC_STATIC'],
            link_with: libfaac_static,
            dependencies: [libm]))

    test('test_unit_faac_tns',
        executable('test_faac_tns', 'test_faac_tns.c',
            include_directories: ['..', '../..', '../../include', '../../common'],
            c_args: common_args['c_args'] + ['-DFAAC_STATIC'],
            link_with: libfaac_static,
            dependencies: [libm]))

    if encoder_sbr
        test('test_unit_faac_sbr_grid',
            executable('test_faac_sbr_grid', 'test_faac_sbr_grid.c',
                include_directories: ['..', '../..', '../../include', '../../common'],
                c_args: common_args['c_args'] + ['-DFAAC_STATIC'],
                link_with: libfaac_static,
                dependencies: [libm]))
    endif

    if encoder_usac
        usac_test_libs = [libfaac_static]
        if encoder_sbr and get_option('max-channels') >= 2
            usac_test_libs += static_library('faac_test_cues',
                'usac/cues.c', '../../libfaad/bits.c', '../../libfaad/usac_mps_cues.c',
                include_directories: ['../../libfaad', '../..', '../../include', common_inc],
                c_args: c_args + ['-DCOMMON_PREFIX=faad_', '-DFAAD_STATIC'],
                build_by_default: false)
        endif
        test('test_unit_faac_usac',
            executable('test_faac_usac', 'test_faac_usac.c', 'usac/bitreader.c',
                '../../common/usac_lpd_freq.c',
                include_directories: ['..', '../..', '../../include', '../../common'],
                c_args: common_args['c_args'] + ['-DFAAC_STATIC'],
                link_with: usac_test_libs,
                dependencies: [libm]))
    endif
endif

# Its own build of the library, with the allocator replaced.
test('test_unit_faac_alloc',
    executable('test_faac_alloc', ['test_faac_alloc.c', libfaac_src],
        include_directories: ['..', '../..', '../../include', common_inc],
        c_args: common_args['c_args'] + ['-DFAAC_STATIC'] +
                ((cc.get_argument_syntax() == 'msvc') ? ['/FI' + meson.current_source_dir() / 'test_alloc.h']
                                                      : ['-include', meson.current_source_dir() / 'test_alloc.h']),
        link_with: quantize_simd_libs,
        dependencies: common_args['dependencies']))

# quantize.c is included into the test so the static kernels are reachable.
if is_variable('libfaac_static') and config_h.get('HAVE_SSE2')
    test('test_unit_faac_quantize',
        executable('test_faac_quantize', 'test_faac_quantize.c',
            include_directories: ['..', '../..', '../../include', common_inc],
            c_args: common_args['c_args'],
            link_with: [libfaac_static, quantize_sse],
            dependencies: [libm, codec_dep]))
endif

if encoder_ps
    test('test_unit_faac_ps',
        executable('test_faac_ps', ['test_faac_ps.c', '../ps.c', '../bitstream.c',
                                    '../ps_huff_tables.c', '../../common/fft.c'],
            include_directories: ['..', '../..', '../../include', common_inc],
            c_args: common_args['c_args'] + [(cc.get_argument_syntax() == 'msvc') ? '/UNDEBUG' : '-UNDEBUG'],
            dependencies: [libm]))
endif

test('test_unit_faac_ps_api',
    executable('test_faac_ps_api', 'test_faac_ps_api.c',
        include_directories: ['..', '../..', '../../include'],
        link_with: libfaac,
        c_args: c_args + [(cc.get_argument_syntax() == 'msvc') ? '/UNDEBUG' : '-UNDEBUG']))

if encoder_drc
    test_faac_drc = executable('test_faac_drc', 'test_faac_drc.c',
        include_directories: ['..', '../..', '../../include'],
        link_with: [libfaac],
        dependencies: [libm],
        c_args: c_args + [(cc.get_argument_syntax() == 'msvc') ? '/UNDEBUG' : '-UNDEBUG'])
    # Encode tens of seconds of audio; ~80x slower under qemu-user.
    foreach c : ['off_baseline_hash', 'auto_encoder_integration',
                 'release_reaches_target', 'surround_weights_symmetric',
                 'surround_weights_71', 'weights_512', 'gain_aligned_with_audio',
                 'pce_before_fil', 'zero_reference', 'invalid_profile']
        test('test_unit_faac_drc_' + c, test_faac_drc, args: [c])
    endforeach
    # profile_curves is the slowest case, 40 encodes, so it is split into shards
    # (see tests/shard.h).
    foreach shard : range(5)
        test('test_unit_faac_drc_profile_curves_' + shard.to_string(), test_faac_drc,
             args: ['profile_curves', shard.to_string(), '5'], timeout: 60,
             priority: medium_test_priority)
    endforeach
endif

test('test_unit_faac_info',
    executable('test_faac_info', 'test_faac_info.c',
        include_directories: ['..', '../..', '../../include'],
        link_with: libfaac,
        c_args: c_args + [(cc.get_argument_syntax() == 'msvc') ? '/UNDEBUG' : '-UNDEBUG']))

test('test_unit_faac_abi',
    executable('test_faac_abi', 'test_faac_abi.c',
        include_directories: ['..', '../..', '../../include'],
        link_with: libfaac,
        c_args: c_args + [(cc.get_argument_syntax() == 'msvc') ? '/UNDEBUG' : '-UNDEBUG']))

test('test_unit_faac_tables',
    executable('test_faac_tables', 'test_faac_tables.c', 'test_faac_tables_const.c',
        include_directories: ['..', '../..', '../../include', '../../common', '../../common/tests'],
        c_args: common_args['c_args'],
        dependencies: [libm]))
