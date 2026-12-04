project('scp_rdma', 'cpp', version: '2.0', default_options: ['cpp_std=c++17'])

# 公共编译选项
common_cppflags = [
  '-Wall',
  '-Wextra',
  '-O2',
  '-g',
  '-D_POSIX_C_SOURCE=200809L'
]

# 依赖库
rdma_deps = [
  dependency('librdmacm'),
  dependency('libibverbs'),
  dependency('threads')
]

# 底层 RDMA 传输库源文件
lib_dir = '../rdma_trans_src'
lib_sources = [
  lib_dir / 'rdma_socket/rdma_trans.cpp',
  lib_dir / 'rdma_cdc/rdma_cdc.cpp'
]

# scp_rdma 主程序源文件
scp_sources = [
  'scp_rdma_main.cpp',
  'scp_rdma_sender.cpp',
  'scp_rdma_receiver.cpp'
]

# 头文件包含路径
inc_dirs = include_directories('.', lib_dir, lib_dir / 'rdma_socket', lib_dir / 'rdma_cdc')

# 生成 scp_rdma 可执行文件
executable('scp_rdma',
  sources: scp_sources + lib_sources,
  include_directories: inc_dirs,
  cpp_args: common_cppflags,
  dependencies: rdma_deps,
  install: true
)
