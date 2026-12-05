# Meson build: the cerveur library (static and shared), the demo server and a
# pkg-config file. The same outputs as CMakeLists.txt.
#
#   deploy/fetch_deps.sh                      # llhttp, STC and yyjson, pinned
#   meson setup build && meson compile -C build && meson install -C build
#
# Then: cc app.c $(pkg-config --cflags --libs cerveur), with #include <cerveur/server.h>
project('cerveur', 'c', version: '0.4.0', license: 'MIT', meson_version: '>= 0.60',
        default_options: ['c_std=gnu11', 'buildtype=release', 'optimization=3', 'b_pie=true'])

cc = meson.get_compiler('c')
fs = import('fs')
foreach dep : ['llhttp/include/llhttp.h', 'llhttp/src/llhttp.c', 'stc/coroutine.h']
  if not fs.exists(dep)
    error(dep + ' is missing: run deploy/fetch_deps.sh first')
  endif
endforeach

windows = host_machine.system() == 'windows'
deps = [dependency('threads')]
if windows
  deps += cc.find_library('ws2_32')
endif
inc = include_directories('.', 'llhttp/include')
# The JSON reader (http_json_body): yyjson, compiled in with the third-party sources.
third_party = ['llhttp/src/api.c', 'llhttp/src/http.c', 'llhttp/src/llhttp.c']
yy = []
if get_option('yyjson')
  if not fs.exists('yyjson/yyjson.c')
    error('yyjson/yyjson.c is missing: run deploy/fetch_deps.sh first (or -Dyyjson=false)')
  endif
  third_party += ['yyjson/yyjson.c']
  yy = ['-DHTTP_YYJSON']
endif
dbg = get_option('handler_debug') ? ['-DHTTP_DEBUG'] : []   # (development only: see README)

# Hardening flags (the same as CMake's CERVEUR_HARDENING and the release builds).
harden_c = []
harden_ld = []
if get_option('hardening') and cc.get_id() in ['gcc', 'clang']
  harden_c += ['-fstack-protector-strong']
  if get_option('buildtype') != 'debug'
    harden_c += ['-D_FORTIFY_SOURCE=3']
  endif
  if host_machine.cpu_family() == 'x86_64'
    harden_c += ['-fcf-protection']
  endif
  if windows
    harden_ld += ['-Wl,--dynamicbase,--nxcompat,--high-entropy-va']
  else
    harden_c += ['-fstack-clash-protection']
    harden_ld += ['-Wl,-z,relro', '-Wl,-z,now', '-Wl,-z,noexecstack']
  endif
endif
warn = ['-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-sign-compare']

# llhttp on its own (without cerveur's warnings), linked into everything.
llhttp = static_library('llhttp_internal', third_party,
                        include_directories: inc, c_args: harden_c, pic: true, install: false)

lib_ld = harden_ld
if windows
  lib_ld += ['-Wl,--export-all-symbols']    # (llhttp's dllexport would hide the rest)
endif
cerveur = both_libraries('cerveur', 'server.c',
  c_args: warn + harden_c + yy + dbg + ['-DSERVER_NO_MAIN'], link_args: lib_ld,
  include_directories: inc, link_whole: llhttp, dependencies: deps,
  version: meson.project_version(),
  soversion: '@0@.@1@'.format(meson.project_version().split('.')[0], meson.project_version().split('.')[1]),
  install: true)

if get_option('demo')
  executable('cerveur-demo', 'server.c', c_args: warn + harden_c + yy + dbg, link_args: harden_ld,
             include_directories: inc, link_with: llhttp, dependencies: deps, install: true)
endif

if get_option('tests')
  test('unit', executable('cerveur-test-unit', 'tests/test_unit.c', c_args: warn + yy,
                          link_with: cerveur.get_static_lib(), dependencies: deps))
endif

install_headers('server.h', subdir: 'cerveur')
install_headers('stc/coroutine.h', subdir: 'cerveur/stc')
if get_option('yyjson')
  install_headers('yyjson/yyjson.h', subdir: 'cerveur')   # <cerveur/yyjson.h>
endif

pkg = import('pkgconfig')
pkg.generate(cerveur, name: 'cerveur', description: 'Multi-core HTTP/1.1 server library on stackless coroutines',
             url: 'https://github.com/mancap314/cerveur')
