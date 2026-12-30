#!/bin/bash
#
# Script to create an application bundle from build files
#
# Usage note:   Define CODECERT to properly sign app bundle. As example:
#               $ export CODECERT="developer@apple.id"
#               The mail address is the email/id of your developer certificate.
#
#               Additionally define NOTARYPROFILE to submit the signed bundle to
#               Apple's notary service and staple the ticket to it. As example:
#               $ export NOTARYPROFILE="darktable-notary"
#               The name refers to a keychain profile previously created with:
#               $ xcrun notarytool store-credentials "darktable-notary" \
#                     --apple-id "developer@apple.id" --team-id "TEAMID1234" \
#                     --password "app-specific-password"
#               Notarization requires CODECERT to be set as well.
#
#               Alternatively define NOTARYARGS to pass credentials to notarytool
#               directly, which is how CI supplies an App Store Connect API key:
#               $ export NOTARYARGS="--key key.p8 --key-id KEYID --issuer UUID"
#               NOTARYARGS takes precedence over NOTARYPROFILE.
#

# Exit in case of error
set -e -o pipefail
trap 'echo "${BASH_SOURCE[0]}{${FUNCNAME[0]}}:${LINENO}: Error: command \`${BASH_COMMAND}\` failed with exit code $?"' ERR

# Ensure we use system tools (BSD sed, find, etc.) even if user has GNU tools in PATH
export PATH="/usr/bin:/bin:$PATH"

# Go to directory of script
scriptDir=$(dirname "$0")
cd "$scriptDir"/

# Define base variables
buildDir="../../build/macosx"
dtPackageDir="$buildDir"/package
dtAppName="darktable"
dtWorkingDir="$dtPackageDir"/"$dtAppName".app
dtResourcesDir="$dtWorkingDir"/Contents/Resources
dtExecDir="$dtWorkingDir"/Contents/MacOS
dtExecutables=$(echo "$dtExecDir"/darktable{,-chart,-cli,-cltest,-generate-cache,-rs-identify,-curve-tool,-noiseprofile,-mcp})
homebrewHome=$(brew --prefix)

# Extract darktable version number and commit
dt_version_full=$(cat ../../build/bin/version_gen.c | grep darktable_package_version | cut -d'"' -f2)
dt_version=$(echo $dt_version_full | cut -d'+' -f1)
dt_commit=$(echo $dt_version_full | cut -d'+' -f2 | cut -d'~' -f1)
if [[ "$dt_version" = "$dt_commit" ]]; then
  dt_commit="0"
fi

# Install direct and transitive dependencies
function install_dependencies {
    local hbDependencies

    absolutePath=$(dirname $(grealpath "$1"))

    # Get dependencies of current executable
    oToolLDependencies=$(otool -L "$1" 2>/dev/null | grep compatibility | cut -d\( -f1 | sed 's/^[[:blank:]]*//;s/[[:blank:]]*$//' | uniq)

    # Handle library relative paths
    oToolLDependencies=$(echo "$oToolLDependencies" | sed "s#@loader_path#${absolutePath}#")
    oToolLDependencies=$(echo "$oToolLDependencies" | sed "s#@rpath#${absolutePath}#")

    # Filter for homebrew dependencies
    if [[ "$oToolLDependencies" == *"$homebrewHome"* ]]; then
        hbDependencies=$(echo "$oToolLDependencies" | grep "$homebrewHome")
    fi

    # Check for any homebrew dependencies
    if [[ -n "$hbDependencies" && "$hbDependencies" != "" ]]; then

        # Iterate over homebrew dependencies to install them accordingly
        for hbDependency in $hbDependencies; do
            # Skip dependency if it is a dependency of itself
            if [[ "$hbDependency" != "$1" ]]; then

                # Store file name
                dynDepOrigFile=$(basename "$hbDependency")
                dynDepTargetFile="$dtResourcesDir/lib/$dynDepOrigFile"

                # Install dependency if not yet existent
                if [[ ! -f "$dynDepTargetFile" ]]; then
                    echo "Installing dependency $hbDependency of $1"

                    # Copy dependency as not yet existent
                    cp -L "$hbDependency" "$dynDepTargetFile"

                    # Handle transitive dependencies
                    install_dependencies "$hbDependency"
                fi
            fi
        done

    fi
}

# Reset executable path to relative path
# Background: see e.g. http://clarkkromenaker.com/post/library-dynamic-loading-mac/
function reset_exec_path {
    local hbDependencies

    # Store file name
    libraryOrigFile=$(basename "$1")

    # Get shared libraries used of current executable
    oToolLDependencies=$(otool -L "$1" 2>/dev/null | grep compatibility | cut -d\( -f1 | sed 's/^[[:blank:]]*//;s/[[:blank:]]*$//' | uniq)

    # Handle libdarktable.dylib
    if [[ "$oToolLDependencies" == *"@rpath/libdarktable.dylib"* && "$1" != *"libdarktable.dylib"* ]]; then
        # Only need to reset binaries that live outside of lib/darktable
        oToolLoader=$(otool -l "$1" 2>/dev/null | grep '@loader_path' | cut -d\( -f1 | sed 's/^[[:blank:]]*path[[:blank:]]*//;s/[[:blank:]]*$//' )
        if [[ "$oToolLoader" == "@loader_path/../lib/darktable" ]]; then
            echo "Resetting loader path for libdarktable.dylib of $libraryOrigFile"
            install_name_tool -rpath @loader_path/../lib/darktable @loader_path/../Resources/lib/darktable "$1" || true
        fi
    fi

    # Handle library relative paths
    oToolLDependencies=$(echo "$oToolLDependencies" | sed "s#@loader_path/[../]*opt/#${homebrewHome}/opt/#")

    # Filter for any homebrew specific paths
    if [[ "$oToolLDependencies" == *"$homebrewHome"* ]]; then
        hbDependencies=$(echo "$oToolLDependencies" | grep "$homebrewHome")
    fi

    # Check for any homebrew dependencies
    if [[ -n "$hbDependencies" && "$hbDependencies" != "" ]]; then

        # Iterate over homebrew dependencies to reset path accordingly
        for hbDependency in $hbDependencies; do

            # Store file name
            dynDepOrigFile=$(basename "$hbDependency")
            dynDepTargetFile="$dtResourcesDir/lib/$dynDepOrigFile"

            echo "Resetting executable path for $dynDepOrigFile of $libraryOrigFile"

            # Set correct executable path
            install_name_tool -change "$hbDependency" "@executable_path/../Resources/lib/$dynDepOrigFile" "$1"  || true

            # Check for loader paths
            oToolLoader=$(otool -L "$1" 2>/dev/null | grep '@loader_path' | grep $dynDepOrigFile | cut -d\( -f1 | sed 's/^[[:blank:]]*//;s/[[:blank:]]*$//' ) || true
            if [[ -n "$oToolLoader" ]]; then
                echo "Resetting loader path for $hbDependency of $libraryOrigFile"
                oToolLoaderNew=$(echo $oToolLoader | sed "s#@loader_path/##" | sed "s#../../../../opt/.*##")
                install_name_tool -change "$oToolLoader" "@loader_path/${oToolLoaderNew}${dynDepOrigFile}" "$1"  || true
            fi
        done

    fi

    # Get shared library id name of current executable
    oToolDDependencies=$(otool -D "$1" 2>/dev/null | sort | uniq)

    # Set correct ID to new destination if required
    if [[ "$oToolDDependencies" == *"$homebrewHome"* ]]; then
        echo "Resetting library ID of $libraryOrigFile"

        # Set correct library id
        # build the path relative to the package by cutting off $dtResourcesDir
        execpath="@executable_path/../Resources${1#$dtResourcesDir}"
        install_name_tool -id "$execpath" "$1"  || true
        # install_name_tool -id "@executable_path/../Resources/lib/$libraryOrigFile" "$1"  || true
    fi

    # Check for rpaths
    oToolRpaths=$(otool -L "$1" 2>/dev/null | grep '@rpath' | cut -d\( -f1 | sed 's/^[[:blank:]]*//;s/[[:blank:]]*$//' ) || true
    if [[ -n "$oToolRpaths" ]]; then
        for oToolRpath in $oToolRpaths; do
            oToolRpathNew=$(echo $oToolRpath | sed "s#@rpath/##")
            if [[ "$oToolRpathNew" != "libdarktable.dylib" ]]; then
                install_name_tool -change "$oToolRpath" "@executable_path/../Resources/lib/$oToolRpathNew" "$1" || true
            fi
        done
    fi
}

# Search and install any translation files
function install_translations {

    # Find relevant translation files
    translationFiles=$(find "$homebrewHome"/share/locale -name "$1".mo)

    for srcTranslFile in $translationFiles; do

        # Define target filename
        targetTranslFile=${srcTranslFile//"$homebrewHome"/"$dtResourcesDir"}

        # Create directory if not yet existing
        targetTranslDir=$(dirname "$targetTranslFile")
        if [[ ! -d "$targetTranslDir" ]]; then
            mkdir -p "$targetTranslDir"
        fi
        # Copy translation file
        cp -L "$srcTranslFile" "$targetTranslFile"
    done
}

# Install share directory
function install_share {

    # Define source and target directory
    srcShareDir="$homebrewHome/share/$1"
    targetShareDir="$dtResourcesDir/share/"

    # Copy share directory
    cp -RL "$srcShareDir" "$targetShareDir"
}

# Check for previous attempt and clean
if [[ -d "$dtWorkingDir" ]]; then
    echo "Deleting directory $dtWorkingDir ... "
    chown -R "$USER" "$dtWorkingDir"
    rm -Rf "$dtWorkingDir"
fi

# Create basic structure
mkdir -p "$dtExecDir"
mkdir -p "$dtResourcesDir"/share/applications
mkdir -p "$dtResourcesDir"/etc/gtk-3.0

# exiv2 expects the localization files in '../share/locale'
ln -s "Resources/share" "$dtWorkingDir"/Contents/share

# Add basic elements
cp Info.plist "$dtWorkingDir"/Contents/
echo "APPL$dtAppName" >>"$dtWorkingDir"/Contents/PkgInfo
cp Icons.icns "$dtResourcesDir"/

# Set version information
sed -i '' 's|{VERSION}|'$(echo $dt_version)'|' "$dtWorkingDir"/Contents/Info.plist
sed -i '' 's|{COMMITS}|'$(echo $dt_commit)'|' "$dtWorkingDir"/Contents/Info.plist

# Generate settings.ini
echo "[Settings]
gtk-icon-theme-name = Adwaita
" >"$dtResourcesDir"/etc/gtk-3.0/settings.ini

# Add darktable executables
cp "$buildDir"/bin/darktable{,-chart,-cli,-cltest,-generate-cache,-rs-identify,-mcp} "$dtExecDir"/

# Add darktable tools if existent
if [[ -d "$buildDir"/libexec/darktable/tools ]]; then
    cp "$buildDir"/libexec/darktable/tools/* "$dtExecDir"/
fi

# Add darktable directories
cp -R "$buildDir"/{lib,share} "$dtResourcesDir"/

# Install homebrew dependencies of darktable executables
for dtExecutable in $dtExecutables; do
    if [[ -f "$dtExecutable" ]]; then
        install_dependencies "$dtExecutable"
    fi
done

# Add homebrew shared objects
dtSharedObjDirs="ImageMagick gtk-3.0 gdk-pixbuf-2.0 gio"
for dtSharedObj in $dtSharedObjDirs; do
    mkdir "$dtResourcesDir"/lib/"$dtSharedObj"
    cp -LR "$homebrewHome"/lib/"$dtSharedObj"/* "$dtResourcesDir"/lib/"$dtSharedObj"/
done

# Homebrew's `sdl2` is sdl2-compat, which dlopen()s libSDL3 at runtime —
# otool can't see that, so install_dependencies misses it; copy explicitly
sdl3Source="$homebrewHome/opt/sdl3/lib/libSDL3.dylib"
if [[ -f "$sdl3Source" ]]; then
    cp -L "$sdl3Source" "$dtResourcesDir"/lib/libSDL3.dylib
    install_name_tool -id "@executable_path/../Resources/lib/libSDL3.dylib" \
        "$dtResourcesDir"/lib/libSDL3.dylib || true
fi

dtSharedObjDirs="libgphoto2 libgphoto2_port"
for dtSharedObj in $dtSharedObjDirs; do
    mkdir "$dtResourcesDir"/lib/"$dtSharedObj"
    dtSharedObjVersion=$(pkg-config --modversion "$dtSharedObj")
    cp -LR "$homebrewHome"/lib/"$dtSharedObj"/"$dtSharedObjVersion"/* "$dtResourcesDir"/lib/"$dtSharedObj"
done

# Add homebrew translations
dtTranslations="gtk30 gtk30-properties gtk-mac-integration iso_639-2 gphoto2 exiv2"
for dtTranslation in $dtTranslations; do
    install_translations "$dtTranslation"
done

# Add homebrew share directories
dtShares="lensfun icons iso-codes mime"
for dtShare in $dtShares; do
    install_share "$dtShare"
done

# Update icon caches
gtk3-update-icon-cache -f "$dtResourcesDir"/share/icons/Adwaita
gtk3-update-icon-cache -f "$dtResourcesDir"/share/icons/hicolor

# Try updating lensfun
lensfun-update-data || true
lfLatestData="$HOME"/.local/share/lensfun/updates/version_1
if [[ -d "$lfLatestData" ]]; then
    echo "Adding latest lensfun data from $lfLatestData."
    cp -R "$lfLatestData" "$dtResourcesDir"/share/lensfun/
fi

# Add glib gtk settings schemas
glibSchemasDir="$dtResourcesDir"/share/glib-2.0/schemas
if [[ ! -d "$glibSchemasDir" ]]; then
    mkdir -p "$glibSchemasDir"
fi
cp -L "$homebrewHome"/share/glib-2.0/schemas/org.gtk.Settings.*.gschema.xml "$glibSchemasDir"/
# Compile glib schemas
glib-compile-schemas "$dtResourcesDir"/share/glib-2.0/schemas/

# Make sure no module cache still points into the Homebrew prefix: if one does,
# the bundle loads Homebrew's GTK next to its own copy on Macs that have it
function check_cache_paths {
    if grep -v '^#' "$1" | grep -q "$homebrewHome/"; then
        echo "Error: $1 still references $homebrewHome:"
        grep -v '^#' "$1" | grep "$homebrewHome/"
        exit 1
    fi
}

# Define gtk-query-immodules-3.0
# The cache names the module and locale directories by their Cellar path, which
# carries the formula revision (e.g. gtk+3/3.24.52_1) that pkg-config does not
# report, so match whatever directory sits in between
immodulesCacheFile="$dtResourcesDir"/lib/gtk-3.0/3.0.0/immodules.cache
sed -i '' -E "s#\"$homebrewHome[^\"]*/lib/gtk-3.0/3.0.0/immodules/#\"@executable_path/../Resources/lib/gtk-3.0/3.0.0/immodules/#g" "$immodulesCacheFile"
sed -i '' -E "s#\"$homebrewHome[^\"]*/share/locale\"#\"@executable_path/../Resources/share/locale\"#g" "$immodulesCacheFile"
check_cache_paths "$immodulesCacheFile"
# Rename and move it to the right place
mv "$immodulesCacheFile" "$dtResourcesDir"/etc/gtk-3.0/gtk.immodules

# Define gdk-pixbuf-query-loaders
loadersCacheFile="$dtResourcesDir"/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache
sed -i '' -E "s#\"$homebrewHome[^\"]*/lib/gdk-pixbuf-2.0/2.10.0/loaders/#\"@executable_path/../Resources/lib/gdk-pixbuf-2.0/2.10.0/loaders/#g" "$loadersCacheFile"
check_cache_paths "$loadersCacheFile"
# Move it to the right place
mv "$loadersCacheFile" "$dtResourcesDir"/etc/gtk-3.0/

# ImageMagick config files
cp -R $homebrewHome/Cellar/imagemagick/*/etc $dtResourcesDir

# Install homebrew dependencies of lib subdirectories
dtLibFiles=$(find -E "$dtResourcesDir"/lib/*/* -regex '.*\.(so|dylib)')
for dtLibFile in $dtLibFiles; do
    install_dependencies "$dtLibFile"
done

# Reset executable paths to relative path
dtExecFiles="$dtExecutables"
dtExecFiles+=" "
dtExecFiles+=$(find -E "$dtResourcesDir"/lib -regex '.*\.(so|dylib)')
for dtExecFile in $dtExecFiles; do
    if [[ -f "$dtExecFile" ]]; then
        reset_exec_path "$dtExecFile"
    fi
done

# Add gtk files
cp defaults.list "$dtResourcesDir"/share/applications/
cp open.desktop "$dtResourcesDir"/share/applications/

# Add gtk Mac theme (to enable default macos keyboard shortcuts)
if [[ ! -d "$dtResourcesDir"/share/themes/Mac/gtk-3.0 ]]; then
    mkdir -p "$dtResourcesDir"/share/themes/Mac/gtk-3.0
fi
cp -L "$homebrewHome"/share/themes/Mac/gtk-3.0/gtk-keys.css "$dtResourcesDir"/share/themes/Mac/gtk-3.0/

# Sign app bundle
if [ -n "$CODECERT" ]; then
    # Use certificate if one has been provided.
    # Sign inside-out rather than with --deep, which Apple deprecated for signing.
    # --timestamp is mandatory for notarization, and codesign does not add a
    # secure timestamp unless asked for one.

    # Under Resources only actual Mach-O files need a signature of their own;
    # everything else there is sealed as a resource by the bundle signature
    find ${dtWorkingDir}/Contents/Resources/lib -type f | while read -r resourceFile; do
        if file -b "$resourceFile" | grep -q "Mach-O"; then
            codesign --verbose --force --timestamp --options runtime -i "org.darktable" -s "${CODECERT}" "$resourceFile"
        fi
    done

    # Contents/MacOS is different: codesign treats every file in it as nested
    # code, so the helper scripts and data files living next to the executables
    # have to be signed too, or the bundle signature fails on them.
    # The main executable is skipped here: handing codesign the path of a
    # bundle's CFBundleExecutable makes it sign the whole bundle instead of just
    # that file, which would walk the still-unsigned rest of this directory and
    # fail. The bundle signature below covers it.
    find ${dtExecDir} -type f ! -name "$dtAppName" | while read -r execFile; do
        codesign --verbose --force --timestamp --options runtime -i "org.darktable" -s "${CODECERT}" "$execFile"
    done

    codesign --verbose --force --timestamp --options runtime -i "org.darktable" -s "${CODECERT}" ${dtWorkingDir}
else
    # Use ad-hoc signing and preserve metadata
    find ${dtWorkingDir}/Contents/Resources/lib -type f -exec codesign --verbose --force --preserve-metadata=entitlements,requirements,flags,runtime -i "org.darktable" -s - \{} \;
    codesign --deep --verbose --force --preserve-metadata=entitlements,requirements,flags,runtime -i "org.darktable" -s - ${dtWorkingDir}
fi

# Notarize app bundle and staple the ticket to it.
# This has to happen here rather than in script 4, because script 4 builds the
# dmg out of this directory and the app needs to carry its ticket by then.
# Credentials come either from a keychain profile (NOTARYPROFILE, convenient
# interactively) or as raw notarytool arguments (NOTARYARGS, used by CI, which
# passes an App Store Connect API key in from its secrets).
if [ -n "$NOTARYARGS" ]; then
    notaryCreds=($NOTARYARGS)
elif [ -n "$NOTARYPROFILE" ]; then
    notaryCreds=(--keychain-profile "$NOTARYPROFILE")
else
    notaryCreds=()
fi

if [ -n "$CODECERT" ] && [ ${#notaryCreds[@]} -gt 0 ]; then
    echo "Notarizing $dtWorkingDir (this takes a few minutes) ..."

    # Use ditto rather than zip: zip mangles the symlinks and resource forks
    # that the bundle contains, which makes the notary service reject it
    rm -f "$dtWorkingDir".zip
    ditto -c -k --sequesterRsrc --keepParent "$dtWorkingDir" "$dtWorkingDir".zip

    notaryOutput=$(xcrun notarytool submit "$dtWorkingDir".zip "${notaryCreds[@]}" --wait 2>&1) || true
    echo "$notaryOutput"
    rm -f "$dtWorkingDir".zip

    # notarytool exits 0 even when the submission comes back Invalid, so check
    # the reported status and pull the rejection reasons if it did not pass
    if ! echo "$notaryOutput" | grep -q "status: Accepted"; then
        submissionId=$(echo "$notaryOutput" | grep -m1 "  id:" | awk '{print $2}') || true
        if [ -n "$submissionId" ]; then
            echo "Notarization failed, fetching log for submission $submissionId ..."
            xcrun notarytool log "$submissionId" "${notaryCreds[@]}" || true
        fi
        echo "FATAL: notarization of $dtWorkingDir FAILED!"
        exit 1
    fi

    xcrun stapler staple "$dtWorkingDir"
fi
