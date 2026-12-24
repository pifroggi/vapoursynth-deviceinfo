project('deviceinfo', 'cpp',
  default_options: ['cpp_std=c++17', 'buildtype=release', 'warning_level=3', 'b_vscrt=mt'],
)

python = import('python').find_installation(pure: false)
# Passing the file to run_command also makes Meson reconfigure on version changes.
version = run_command(python, '-c', '''
import sys, tomllib
with open(sys.argv[1], 'rb') as f:
    major, minor = map(int, tomllib.load(f)['project']['version'].split('.'))
if not (0 <= major <= 32767 and 0 <= minor <= 65535):
    raise ValueError('Version exceeds the VapourSynth plugin version range')
print(major, minor)
''', files('pyproject.toml'), check: true).stdout().strip().split()

vs_include = run_command(python, '-c',
  'import vapoursynth; print(vapoursynth.get_include())', check: true,
).stdout().strip()

vk_include = run_command(python, '-c',
  'import os; print(os.getenv("VULKAN_HEADERS_DIR", ""))', check: true,
).stdout().strip()
includes = [include_directories(vs_include)]
if vk_include != ''
  includes += include_directories(vk_include)
elif import('fs').is_dir('Vulkan-Headers-1.4.341/include')
  includes += include_directories('Vulkan-Headers-1.4.341/include')
endif

cpp = meson.get_compiler('cpp')
deps = []
if host_machine.system() == 'linux'
  deps += cpp.find_library('dl')
elif host_machine.system() == 'windows'
  deps += cpp.find_library('advapi32')
  if cpp.get_id() == 'gcc'
    add_project_link_arguments('-static', language: 'cpp')
  endif
endif

shared_module('deviceinfo', 'src/deviceinfo.cpp',
  include_directories: includes,
  dependencies: deps,
  cpp_args: ['-DVS_USE_API_43', '-DDEVICEINFO_MAJOR=' + version[0], '-DDEVICEINFO_MINOR=' + version[1]],
  gnu_symbol_visibility: 'hidden',
  name_prefix: '',
  install: true,
  install_dir: python.get_install_dir() / 'vapoursynth/plugins',
)
