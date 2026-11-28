# Shared by the gates that need packages a rootfs may lack: install a pinned
# archive of Alpine APKs into a rootfs as one virtual package for a run, and
# put the rootfs back afterwards.  Sourced (QNX sh), never run.
#
# The caller sets, before pinned_setup:
#   pinned_root      the rootfs (host path)
#   pinned_linuxemu  the core that runs the rootfs's apk
#   pinned_archive   the directory holding the APKs
#   pinned_manifest  the sha256 manifest (docs/*-runtime-apks.sha256)
#   pinned_prefix    the path prefix of each manifest entry
#                    (artifacts/<archive>/)
#   pinned_virtual   the virtual package name (.linuxemu-...)
#   pinned_tag       a file-name tag for the scratch files under the
#                    rootfs's /tmp (linuxemu-...)
#   pinned_label     the prefix of every message
#
# Every APK is checked against the manifest first.  The install is refused
# when the rootfs has one of the archive's packages at another version (apk
# add would replace it, and apk del of the virtual package would leave the
# archive's version behind).  pinned_remove deletes the virtual package and
# then requires the world file and every installed name-version to be what
# they were before; otherwise it sets pinned_restore_failed=1.

pinned_setup()
{
    pinned_staging="$pinned_root/tmp/$pinned_tag-apks"
    pinned_world_before="$pinned_root/tmp/$pinned_tag-world.before"
    pinned_packages_before="$pinned_root/tmp/$pinned_tag-packages.before"
    pinned_packages_after="$pinned_root/tmp/$pinned_tag-packages.after"
    pinned_installed=0
    pinned_restore_failed=0
}

pinned_apk()
{
    LINUXEMU_ROOT="$pinned_root" "$pinned_linuxemu" "$pinned_root/sbin/apk" \
        ${1+"$@"}
}

# 0 when an interrupted run left its install behind (the world copy or the
# virtual package): the caller must refuse to run, and print
# pinned_stale_help.
pinned_stale()
{
    if [ -e "$pinned_world_before" ]; then
        return 0
    fi
    [ -f "$pinned_root/sbin/apk" ] &&
        pinned_apk info -e "$pinned_virtual" >/dev/null 2>&1
}

pinned_stale_help()
{
    echo "$pinned_label: FAILED: stale install from an interrupted run;" \
        "remove it with:" >&2
    echo "  LINUXEMU_ROOT=$pinned_root $pinned_linuxemu" \
        "$pinned_root/sbin/apk del $pinned_virtual; rm -f" \
        "$pinned_world_before $pinned_packages_before" >&2
}

# 0 when the archive, its manifest and the rootfs's apk are all there.
pinned_available()
{
    [ -d "$pinned_archive" ] && [ -f "$pinned_manifest" ] &&
        [ -f "$pinned_root/sbin/apk" ]
}

# Every installed package as name-version, sorted, into $1.
pinned_installed_packages()
{
    pinned_apk info -v > "$1.raw" 2>/dev/null || { rm -f "$1.raw"; return 1; }
    sort "$1.raw" > "$1"
    sort_status=$?
    rm -f "$1.raw"
    return "$sort_status"
}

# The archive's APKs, checked against the pinned manifest, copied into the
# staging directory.
pinned_stage()
{
    # A directory left by an interrupted run could hold other APKs.
    rm -rf "$pinned_staging"
    mkdir -p "$pinned_staging" || return 1
    sed "s#  $pinned_prefix#  #" "$pinned_manifest" \
        > "$pinned_staging/manifest" || return 1
    (cd "$pinned_archive" && sha256sum -c "$pinned_staging/manifest") ||
        return 1
    for apk_name in $(sed 's/^[0-9a-f]*  //' "$pinned_staging/manifest"); do
        cp "$pinned_archive/$apk_name" "$pinned_staging/" || return 1
    done
    rm -f "$pinned_staging/manifest"
}

# Refuses (1) when a package of the staged archive is installed at another
# version.
pinned_check_conflicts()
{
    split='s/^\(.*\)-\([0-9][^-]*-r[0-9][0-9]*\)$/\1 &/'
    conflicts=0
    sed "$split" "$pinned_packages_before" > "$pinned_packages_before.names" ||
        return 1
    for apk_file in "$pinned_staging"/*.apk; do
        base=${apk_file##*/}
        base=${base%.apk}
        name=$(echo "$base" | sed "$split")
        name=${name%% *}
        while read -r installed_name installed; do
            if [ "$installed_name" = "$name" ] &&
                    [ "$installed" != "$base" ]; then
                echo "$pinned_label: $installed is installed and the" \
                    "archive has $base; installing would replace it" >&2
                conflicts=1
            fi
        done < "$pinned_packages_before.names"
    done
    rm -f "$pinned_packages_before.names"
    return "$conflicts"
}

# Stage, check and install.  0 when installed; otherwise 1 with a message
# (pinned_remove still cleans up after a failed apk add).
pinned_install()
{
    if ! pinned_stage; then
        echo "$pinned_label: the APKs failed the manifest check" >&2
        return 1
    fi
    if ! pinned_installed_packages "$pinned_packages_before"; then
        echo "$pinned_label: FAILED: apk info -v failed before the" \
            "install" >&2
        rm -f "$pinned_packages_before"
        return 1
    fi
    if ! pinned_check_conflicts; then
        echo "$pinned_label: FAILED: refusing to install the APKs over" \
            "other versions of the same packages in $pinned_root" >&2
        rm -f "$pinned_packages_before"
        return 1
    fi
    if ! cp "$pinned_root/etc/apk/world" "$pinned_world_before"; then
        echo "$pinned_label: FAILED: could not copy the world file" >&2
        rm -f "$pinned_world_before" "$pinned_packages_before"
        return 1
    fi
    pinned_installed=1
    (
        cd "$pinned_root" &&
        pinned_apk add --no-network --no-chown --allow-untrusted \
            --virtual "$pinned_virtual" "tmp/$pinned_tag-apks"/*.apk \
            >/dev/null
    )
}

# Idempotent: an EXIT trap may run it again after the normal call, and only
# the first call (pinned_installed=1) can record a restore failure.
pinned_remove()
{
    rm -rf "$pinned_staging"
    if [ "$pinned_installed" -eq 1 ]; then
        pinned_installed=0
        if ! pinned_apk del "$pinned_virtual" >/dev/null; then
            echo "$pinned_label: apk del $pinned_virtual failed" >&2
            pinned_restore_failed=1
        fi
        if ! cmp -s "$pinned_world_before" "$pinned_root/etc/apk/world"; then
            echo "$pinned_label: the Alpine world file was not restored" >&2
            pinned_restore_failed=1
        fi
        # The world file can be restored while a package the archive
        # shares with the rootfs (musl, zlib, ...) stays at another
        # version: compare every installed name-version.
        if ! pinned_installed_packages "$pinned_packages_after"; then
            echo "$pinned_label: apk info -v failed after removal" >&2
            pinned_restore_failed=1
        elif ! cmp -s "$pinned_packages_before" "$pinned_packages_after"
        then
            echo "$pinned_label: FAILED: the installed packages changed" \
                "(< before, > after):" >&2
            diff "$pinned_packages_before" "$pinned_packages_after" >&2
            pinned_restore_failed=1
        fi
        rm -f "$pinned_world_before" "$pinned_packages_before" \
            "$pinned_packages_after"
    fi
}
