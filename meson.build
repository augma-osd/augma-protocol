project('augma-protocol', 'c',
  version : '1.1.0',
  license : 'MIT',
  default_options : [
    'prefix=/usr',
    'c_std=c11',
    'warning_level=2',
    'werror=false',
  ],
)

if host_machine.system() == 'darwin'
  add_project_arguments('-D_DARWIN_C_SOURCE', language : 'c')
else
  add_project_arguments('-D_POSIX_C_SOURCE=200809L', language : 'c')
endif

threads_dep = dependency('threads')
inc = include_directories('include')

install_headers(
  'include/augma/protocol/ctl.h',
  'include/augma/protocol/sideband.h',
  'include/augma/protocol/player_ctl.h',
  'include/augma/protocol/plugin_ctl.h',
  'include/augma/protocol/feed.h',
  subdir : 'augma/protocol',
)

libaugma_protocol = static_library('augma-protocol',
  'src/ctl.c',
  include_directories : inc,
  install : true,
)

libaugma_feed = static_library('augma-feed',
  'src/feed.c',
  include_directories : inc,
  dependencies : [threads_dep],
  install : true,
)

augma_protocol_dep = declare_dependency(
  include_directories : inc,
  link_with : [libaugma_protocol, libaugma_feed],
  dependencies : [threads_dep],
)
meson.override_dependency('augma-protocol', augma_protocol_dep)

pkg = import('pkgconfig')
pkg.generate(
  name : 'augma-protocol',
  filebase : 'augma-protocol',
  description : 'Augma binary IPC control protocol and broadcast feed static libraries',
  version : meson.project_version(),
  libraries : [libaugma_protocol, libaugma_feed],
  libraries_private : [threads_dep],
)

executable('augma-proto-dump',
  'tools/augma-proto-dump.c',
  include_directories : inc,
  link_with : [libaugma_protocol],
  install : true,
)

test_ctl = executable('test_ctl',
  'tests/test_ctl.c',
  include_directories : inc,
  link_with : [libaugma_protocol],
)
test('ctl', test_ctl)

test_feed = executable('test_feed',
  'tests/test_feed.c',
  include_directories : inc,
  link_with : [libaugma_feed],
  dependencies : [threads_dep],
)
test('feed', test_feed)

test_e2e_triangle = executable('test_e2e_triangle',
  'tests/test_e2e_triangle.c',
  include_directories : inc,
  link_with : [libaugma_protocol, libaugma_feed],
  dependencies : [threads_dep],
)
test('e2e_triangle', test_e2e_triangle)
