# Flamingo Store, this copy: build it (the first time, configure) and set up
# the environment to run it from ./install, beside any Bazaar or Flamingo
# Store the system has. Sourced by dev/run.sh and dev/look.sh.
#
# Building needs, besides Bazaar's libraries, blueprint-compiler and
# webkitgtk-6.0; libdex is fetched by meson (subprojects/libdex.wrap).
fstore_build() {
    # (the list of countries is made with Python's babel at build time:
    # without python-babel, a copy of it here, outside the system)
    if ! python3 -c "import babel" 2> /dev/null; then
        [ -d .build-deps/babel ] || { echo "the build needs python-babel"; return 1; }
        export PYTHONPATH="$PWD/.build-deps${PYTHONPATH:+:$PYTHONPATH}"
    fi
    if [ ! -f build/build.ninja ]; then
        # (libdex, built here, without its introspection data: nothing
        # here reads it, and it needs g-ir-scanner)
        meson setup build --wipe --prefix "$PWD/install" -Ddevelopment=true \
            -Dlibdex:introspection=disabled -Dlibdex:vapi=false \
            -Dlibdex:docs=false -Dlibdex:examples=false -Dlibdex:tests=false || return 1
    fi
    ninja -C build install || return 1
    glib-compile-schemas install/share/glib-2.0/schemas 2> /dev/null
    return 0
}

fstore_env() {
    lib=$(cd install && ls -d lib64 lib/x86_64-linux-gnu lib 2> /dev/null | head -1)
    export XDG_DATA_DIRS="$PWD/install/share:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
    export LD_LIBRARY_PATH="$PWD/install/$lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export GSETTINGS_SCHEMA_DIR="$PWD/install/share/glib-2.0/schemas"
    # (it starts its helpers, flamingo-store-dl-worker and its own refresh
    # worker, by name)
    export PATH="$PWD/install/bin:$PATH"
}
