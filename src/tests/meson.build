# CPU-only concurrency tests for the keyed mutex implementation.
# The test binary is a Windows executable and is not registered with the
# meson test harness: run it under Wine, e.g.
#   wine src/tests/keyed_mutex_test.exe

keyed_mutex_test = executable('keyed_mutex_test',
  [ '../d3d11/d3d11_keyed_mutex.cpp', 'keyed_mutex_test.cpp' ],
  dependencies        : [ util_dep ],
  include_directories : [ dxvk_include_path ],
  install             : false,
)
