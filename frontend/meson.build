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

libfaac_for_frontend = get_option('frontend-static') ? libfaac_static : libfaac

libfrontend = static_library('frontend',
    ['input.c', 'mp4write.c', 'charset.c', 'output.c', 'encode_engine.c', 'progress.c', 'help.c',
     'input.h', 'mp4write.h', 'charset.h', 'progress.h', 'help.h', 'output.h', 'encode_engine.h', '../common/endian.h', git_version_h],
    include_directories: ['..', '../include', '../common'],
    link_with: libfaac_for_frontend,
    c_args: has_iconv ? ['-DHAVE_ICONV'] : [],
    dependencies: [libiconv]
)

libshell32 = cc.find_library('shell32', required: target_machine.system() == 'windows')

faac = executable('faac',
    ['main.c'],
    include_directories: ['..', '../include', '../common'],
    link_with: [libfaac_for_frontend, libfrontend],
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
        include_directories: ['..', '../include', '../common'],
        link_with: [libfaac_for_frontend, libfrontend],
        dependencies: [libcomctl32],
        win_subsystem: 'windows',
        install: true
    )
endif

if get_option('muxer')
    # Large-file semantics on 32-bit POSIX for every fopen() and stat() in faam, charset.c's
    # included: without them a file past 2 GiB cannot be opened, and cli_same_file() could not
    # see it.
    faam = executable('faam',
        ['faam_main.c', 'adts.c', 'annexb.c', 'faam_stdio.c', 'charset.c', 'help.c',
         'adts.h', 'annexb.h', 'faam_stdio.h', git_version_h],
        include_directories: ['..', '../include', '../common'],
        link_with: [libfaam_lib],
        c_args: (has_iconv ? ['-DHAVE_ICONV'] : []) + ['-D_FILE_OFFSET_BITS=64'],
        dependencies: [libshell32, libiconv],
        install: true
    )
endif
