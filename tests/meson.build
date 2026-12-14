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
endif

foreach bin : test_bins + test_gui_bins
  test_objects = []
  test_c_args = []
  if bin == 'xfw-workarea-x11'
    # Reuse the private helper's object without exporting its symbols.
    test_objects = [libxfce4windowing.extract_objects(workarea_x11_source)]
    # g_test_init() rejects G_DISABLE_ASSERT even with g_assert_true().
    test_c_args += '-UG_DISABLE_ASSERT'
  endif
  e = executable(
    bin,
    sources: [
      '@0@.c'.format(bin),
    ],
    objects: test_objects,
    c_args: test_c_args,
    include_directories: [
      include_directories('..'),
    ],
    dependencies: [
      gtk,
    ],
    link_with: [
      libxfce4windowing,
    ],
    install: false,
  )

  if bin in test_gui_bins
    test(bin, e, suite: 'gui')
  else
    test(bin, e)
  endif
endforeach
