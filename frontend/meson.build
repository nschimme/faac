# Only charset.c uses iconv, so keep detection scoped here, not project-wide.
libiconv = cc.find_library('iconv', required: false)
has_iconv = cc.has_header('iconv.h') and cc.has_function('iconv_open', dependencies: [libiconv])

# Reruns every build, unlike config.h; only encode_engine.c needs it, so
# it's scoped here, not the root meson.build. No --tags: release tags here
# are lightweight, so this always resolves to the bare short hash rather
# than a tag name -- avoids reconciling it against meson.project_version().
git_version_h = vcs_tag(
    input: 'git_version.h.in',
    output: 'git_version.h',
    replace_string: '@GIT_VERSION@',
    command: ['git', 'describe', '--always', '--dirty'],
    fallback: '',
)

c_args_list = has_iconv ? ['-DHAVE_ICONV'] : []

libshell32 = cc.find_library('shell32', required: target_machine.system() == 'windows')

if get_option('encoder')
    frontend_link_libs = [libfaac, libfaam_lib]
    libfrontend = static_library('frontend',
        ['input.c', 'mp4write.c', 'faam_stdio.c', 'charset.c', 'output.c', 'encode_engine.c', 'progress.c', 'help.c',
         'input.h', 'mp4write.h', 'faam_stdio.h', 'charset.h', 'progress.h', 'output.h', 'encode_engine.h', 'help.h', '../common/endian.h', git_version_h],
        include_directories: ['..', '../include', common_inc],
        link_with: frontend_link_libs,
        c_args: c_args_list,
        dependencies: [libiconv]
    )

    faac = executable('faac',
        ['main.c'],
        include_directories: ['..', '../include'],
        link_with: [libfaac, libfrontend, libfaam_lib],
        dependencies: [libshell32],
        install: true
    )

    if target_machine.system() == 'windows'
        windows = import('windows')
        resource_src = windows.compile_resources('faacgui.rc', 'icon.rc',
            depend_files: 'faacgui.exe.manifest')
        libcomctl32 = cc.find_library('comctl32', required: true)
        faacgui = executable('faacgui',
            ['maingui.c', 'resource.h'] + resource_src,
            include_directories: ['..', '../include'],
            link_with: [libfaac, libfrontend, libfaam_lib],
            dependencies: [libcomctl32],
            win_subsystem: 'windows',
            install: true
        )
    endif
endif

if get_option('decoder')
    decoder_link_libs = [libfaad, libfaam_lib]
    gc_args = []
    if cc.has_link_argument('-Wl,--gc-sections')
        gc_args += ['-Wl,--gc-sections']
    elif cc.has_link_argument('-Wl,-dead_strip')
        gc_args += ['-Wl,-dead_strip']
    endif
    faad = executable('faad',
        ['faad_main.c', 'mp4read.c', 'adts.c', 'charset.c', 'help.c', git_version_h],
        include_directories: ['..', '../include', common_inc],
        link_with: decoder_link_libs,
        c_args: c_args_list,
        link_args: gc_args,
        dependencies: [libshell32, libiconv],
        install: true
    )
    if get_option('encoder') and not meson.is_cross_build()
        test('faad_frontend_test', find_program('python3'),
            args: [files('../tests/faad_frontend_test.py'), faac, faad,
                   get_option('max-channels').to_string(), get_option('decoder-sbr').to_string()])
    endif
endif

if get_option('muxer')
    # Large-file semantics on 32-bit POSIX for every fopen() and stat() in faam, charset.c's
    # included: without them a file past 2 GiB cannot be opened, and cli_same_file() could not
    # see it.
    faam = executable('faam',
        ['faam_main.c', 'adts.c', 'annexb.c', 'faam_stdio.c', 'charset.c', 'help.c',
         'adts.h', 'annexb.h', 'faam_stdio.h', git_version_h],
        include_directories: ['..', '../include', common_inc],
        link_with: [libfaam_lib],
        c_args: c_args_list + ['-D_FILE_OFFSET_BITS=64'],
        dependencies: [libshell32, libiconv],
        install: true
    )
    if get_option('encoder') and get_option('decoder') and not meson.is_cross_build()
        test('faam_cli_test', find_program('python3'),
            args: [files('../tests/faam_cli_test.py'), faac, faam, faad], timeout: 300)
    endif
endif
