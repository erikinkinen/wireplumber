common_deps = [gobject_dep, gio_dep, wp_dep, pipewire_dep]
common_env = common_test_env
common_env.set('G_TEST_SRCDIR', meson.current_source_dir())
common_env.set('G_TEST_BUILDDIR', meson.current_build_dir())

if get_option('dbus-tests')
  test(
    'modules/modem-manager',
    executable('test-modem-manager', 'modem-manager.c',
        dependencies: common_deps),
    env: common_env,
  )

  test(
    'modules/dbus-connection',
    executable('test-dbus-connection', 'dbus-connection.c',
        dependencies: common_deps),
    env: common_env,
  )

  test(
    'modules/reserve-device',
    executable('test-reserve-device', 'reserve-device.c',
      dependencies: common_deps),
    env: common_env,
  )
endif

test(
  'modules/file-monitor',
  executable('test-file-monitor', 'file-monitor.c',
    dependencies: common_deps),
  env: common_env,
)

if alsa_call_dep.found()
  call_tests = ['voice-call-policy', 'voice-call-mixer', 'voice-call-ucm']
  if get_option('dbus-tests')
    call_tests += ['call-audio-bus']
  endif
  foreach name : call_tests
    args = name == 'voice-call-mixer' ? ['-Wl,--wrap=snd_ctl_open'] : []
    if name == 'voice-call-ucm'
      args += ['-Wl,--wrap=snd_use_case_mgr_open']
    endif
    test('modules/' + name,
      executable('test-' + name, name + '.c', '../../modules/' + name + '.c',
        include_directories: include_directories('../../modules'),
        dependencies: common_deps + [alsa_call_dep],
        link_args: args),
      env: common_env,
    )
  endforeach
endif
