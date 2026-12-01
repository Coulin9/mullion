native_sharing = executable('native_sharing', 'sharing.cpp',
  dependencies: [directx_native_dep],
  include_directories: [mullion_include_path, include_directories('../../src/util')],
)

test('native_sharing', native_sharing,
  args: [mullion_native_lib],
  env: ['MULLION_LOG_PATH=none'],
  suite: 'gpu',
)

native_shader_cache = executable('native_shader_cache', 'shader_cache.cpp',
  dependencies: [directx_native_dep],
  include_directories: [mullion_include_path, include_directories('../../src/util', '../../libs')],
)

test('native_shader_cache', find_program('python3', native: true),
  args: [files('shader_cache_test.py'), native_shader_cache, mullion_native_lib],
  env: ['MULLION_LOG_PATH=none'],
  suite: 'gpu',
  is_parallel: false,
  timeout: 120,
)
