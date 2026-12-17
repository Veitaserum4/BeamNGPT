project('beampt', ['cpp', 'c'], version: '0.1.0',
        default_options: ['cpp_std=c++17', 'warning_level=2', 'buildtype=release', 'b_ndebug=if-release'])

# BeamPT: BeamNG.drive (Vulkan renderer, -gfx vk) rendered by OpenRemix.
# A Vulkan layer takes the game's window for the Remix runtime and drops the
# game's own draws; the level is read from its files (src/level) and
# submitted as static instances, as SourcePT does for Source's BSP.
cpp = meson.get_compiler('cpp')
if cpp.get_argument_syntax() == 'msvc'
  add_project_arguments('/utf-8', '-D_CRT_SECURE_NO_WARNINGS', '-DNOMINMAX', '-DWIN32_LEAN_AND_MEAN',
                        language: ['c', 'cpp'])
endif

third_party_inc = include_directories('third_party/stb', 'third_party/pugixml')
src_inc = include_directories('src')

# CPU-only level reader: no Vulkan, no Remix.
level_lib = static_library('beampt_level',
  'src/level/json.cpp', 'src/level/vfs.cpp', 'src/level/scene.cpp', 'src/level/terrain.cpp', 'src/level/shore.cpp',
  'src/level/shape.cpp', 'src/level/materials.cpp', 'src/level/stb_impl.cpp',
  'third_party/pugixml/pugixml.cpp',
  include_directories: [src_inc, third_party_inc])
level_dep = declare_dependency(link_with: level_lib, include_directories: [src_inc, third_party_inc])

executable('beampt_dump', 'tools/beampt_dump.cpp', dependencies: level_dep)

test_exe = executable('level_tests', 'tests/level_tests.cpp', dependencies: level_dep)
test('level', test_exe, args: [get_option('beamng_dir')], timeout: 600)

remix_inc = get_option('openremix_include')
if remix_inc != ''
  vk_inc = get_option('vulkan_include')
  if vk_inc == ''
    vk_inc = run_command('python', '-c', 'import os; print(os.environ.get("VULKAN_SDK", "C:/VulkanSDK/1.4.357.0") + "/Include")',
                         check: true).stdout().strip()
  endif
  # SDL3 headers for the Remix panel's input (the runtime ships SDL3_shared.dll).
  sdl_inc = get_option('sdl_include')
  if sdl_inc == ''
    sdl_inc = remix_inc / '..' / '..' / 'subprojects' / 'SDL3-3.4.14' / 'include'
  endif
  shared_library('VkLayer_beampt',
    'src/layer/vk_layer.cpp', 'src/layer/ui_capture.cpp', 'src/host/remix_host.cpp', 'src/host/level_world.cpp', 'src/host/log.cpp',
    'src/host/exports.cpp', 'src/host/remix_ui.cpp', 'src/host/bridge_udp.cpp', 'src/host/vehicles.cpp', 'src/host/remix_assets.cpp', 'src/host/texture_bake.cpp', 'src/host/sky.cpp',
    include_directories: [src_inc, include_directories(remix_inc, vk_inc, sdl_inc)],
    dependencies: [level_dep, cpp.find_library('user32'), cpp.find_library('ws2_32')],
    vs_module_defs: 'src/layer/exports.def',
    name_prefix: '')
  configure_file(input: 'VkLayer_beampt.json', output: 'VkLayer_beampt.json', copy: true)
endif
