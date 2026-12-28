desktop_file = i18n.merge_file(
        input: 'org.flamingo.Store.desktop.in',
       output: 'org.flamingo.Store.desktop',
         type: 'desktop',
       po_dir: '../po',
      install: true,
  install_dir: get_option('datadir') / 'applications'
)

desktop_utils = find_program('desktop-file-validate', required: false)
if desktop_utils.found()
  test('Validate desktop file', desktop_utils, args: [desktop_file])
endif

appstream_file = i18n.merge_file(
        input: 'org.flamingo.Store.metainfo.xml.in',
       output: 'org.flamingo.Store.metainfo.xml',
       po_dir: '../po',
      install: true,
  install_dir: get_option('datadir') / 'metainfo'
)

appstreamcli = find_program('appstreamcli', required: false, disabler: true)
test('Validate appstream file', appstreamcli,
     args: ['validate', '--no-net', '--explain', appstream_file])

# (automatic updates without a password: its polkit rule names it)
install_data('flamingo-store-update',
  install_dir: get_option('libexecdir') / 'flamingo-store',
  install_mode: 'rwxr-xr-x'
)

install_data('org.flamingo.Store.gschema.xml',
  install_dir: get_option('datadir') / 'glib-2.0' / 'schemas'
)

compile_schemas = find_program('glib-compile-schemas', required: false, disabler: true)
test('Validate schema file',
     compile_schemas,
     args: ['--strict', '--dry-run', meson.current_source_dir()])


service_conf = configuration_data()
service_conf.set('bindir', get_option('prefix') / get_option('bindir'))
# (the service started with the session, so updates are looked for in the
# background: Flamingo Store)
configure_file(
  input: 'org.flamingo.Store.Autostart.desktop.in',
  output: 'org.flamingo.Store.Autostart.desktop',
  configuration: service_conf,
  install_dir: get_option('sysconfdir') / 'xdg' / 'autostart'
)
configure_file(
  input: 'org.flamingo.Store.service.in',
  output: 'org.flamingo.Store.service',
  configuration: service_conf,
  install_dir: get_option('prefix') / 'lib' / 'systemd' / 'user'
)

service_conf = configuration_data()
configure_file(
  input: 'org.flamingo.Store.search-provider.ini.in',
  output: 'org.flamingo.Store.search-provider.ini',
  configuration: service_conf,
  install_dir: get_option('datadir') / 'gnome-shell' / 'search-providers'
)

subdir('icons')
subdir('dbus')
