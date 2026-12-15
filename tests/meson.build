add_test_setup(
  'default',
  exclude_suites: 'gui',
  is_default: true,
)
add_test_setup(
  'full',
)

test_bins = [
]
test_gui_bins = [
  'xfw-enum-monitors',
  'xfw-enum-windows',
  'xfw-enum-workspaces',
  'xfw-monitor-offon',
]

if enable_x11
  test_bins += 'xfw-workarea-x11'
  test_gui_bins += 'xfw-workarea-x11-live'
endif

foreach bin : test_bins + test_gui_bins
  test_sources = ['@0@.c'.format(bin)]
  test_c_args = []
  test_deps = [gtk]
  if bin == 'xfw-workarea-x11'
    test_sources += '../libxfce4windowing/xfw-workarea-x11.c'
    # g_test_init() rejects G_DISABLE_ASSERT even with g_assert_true().
    test_c_args += '-UG_DISABLE_ASSERT'
  elif bin == 'xfw-workarea-x11-live'
    test_deps += x11_deps
  endif
  e = executable(
    bin,
    sources: test_sources,
    c_args: test_c_args,
    include_directories: [
      include_directories('..'),
    ],
    dependencies: test_deps,
    link_with: [
      libxfce4windowing,
    ],
    install: false,
  )

  if bin in test_gui_bins
    test(bin, e, suite: 'gui', is_parallel: bin != 'xfw-workarea-x11-live')
  else
    test(bin, e)
  endif
endforeach
