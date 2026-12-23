param(
    [string]$ReleaseTag = "",
    [string]$Branch = "main",
    [string]$Image = "ghcr.io/telegramdesktop/tdesktop/centos_env:latest"
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path

if (-not (Get-Command docker -ErrorAction SilentlyContinue)) {
    Write-Host "Docker not found. Install WSL2 and Docker Desktop from elevated PowerShell:" -ForegroundColor Yellow
    Write-Host "  winget install --id Microsoft.WSL -e" -ForegroundColor Cyan
    Write-Host "  winget install --id Docker.DockerDesktop -e" -ForegroundColor Cyan
    exit 1
}

docker info 2>&1 | Out-Null
if ($LASTEXITCODE -ne 0) {
    throw "Docker daemon is not running. Start Docker Desktop and try again."
}

$OutLinux = Join-Path $RepoRoot "out_linux"
$LibsDummy = Join-Path $RepoRoot ".libs_dummy_linux"
$TgOwtCompat = Join-Path $RepoRoot ".tg_owt_compat_linux"

New-Item -ItemType Directory -Force -Path $OutLinux, $LibsDummy, $TgOwtCompat | Out-Null

Write-Host "[1/3] Pulling Linux build container ($Image)..." -ForegroundColor Cyan
docker pull $Image
if ($LASTEXITCODE -ne 0) { throw "docker pull failed" }

Write-Host "[2/3] Syncing Linux source volume and building MawGram Linux x64 (Release)..." -ForegroundColor Cyan
$BuildScript = @'
set -euxo pipefail

# Keep a clean native-Linux checkout (LF line endings + real symlinks + fast ext4 I/O)
if [ ! -d /usr/src/tdesktop/.git ]; then
  cd /usr/src/tdesktop
  git init
  git remote add origin https://github.com/mawwki/MawGram.git
  git fetch --depth=1 origin "$BUILD_BRANCH"
  git checkout -f FETCH_HEAD
  git submodule update --init --recursive --depth=1
else
  cd /usr/src/tdesktop
  git fetch --depth=1 origin "$BUILD_BRANCH"
  git reset --hard FETCH_HEAD
  git submodule update --init --recursive --depth=1
fi

if [ ! -f /usr/local/include/tg_owt/system_wrappers/include/field_trial.h ]; then
  if [ ! -f /opt/tg_owt_compat/usr/local/include/tg_owt/system_wrappers/include/field_trial.h ]; then
    if ! pkg-config --exists libpipewire-0.3; then
      git clone -b 0.3.62 --depth=1 https://github.com/PipeWire/pipewire.git /tmp/pipewire
      meson setup /tmp/pipewire/build /tmp/pipewire \
        --buildtype=plain -Dtests=disabled -Dexamples=disabled -Dspa-plugins=disabled -Dsession-managers=
      meson compile -C /tmp/pipewire/build
      meson install -C /tmp/pipewire/build
      rm -rf /tmp/pipewire
    fi
    mkdir -p /tmp/tg_owt && cd /tmp/tg_owt
    git init
    git remote add origin https://github.com/desktop-app/tg_owt.git
    git fetch --depth=1 origin 020feec5c040fdae2cf752c2c2be62ddde7c236d
    git reset --hard FETCH_HEAD
    git submodule update --init --recursive --depth=1
    cmake -B build . -DTG_OWT_DLOPEN_PIPEWIRE=ON
    cmake --build build -j$(nproc)
    rm -rf /opt/tg_owt_compat/*
    DESTDIR=/opt/tg_owt_compat cmake --install build
    cd / && rm -rf /tmp/tg_owt
  fi
  rm -rf /usr/local/include/tg_owt /usr/local/lib/libtg_owt.a /usr/local/lib/cmake/tg_owt
  cp -a /opt/tg_owt_compat/usr/local/. /usr/local/
fi

if [ ! -f /usr/local/lib/libada.a ] && [ ! -f /usr/local/lib64/libada.a ]; then
  git clone -b v3.2.9 --depth=1 https://github.com/ada-url/ada.git /tmp/ada
  cmake -B /tmp/ada/build /tmp/ada \
    -DADA_TESTING=OFF -DADA_TOOLS=OFF -DADA_INCLUDE_URL_PATTERN=OFF \
    -DBUILD_SHARED_LIBS=OFF -DCMAKE_INSTALL_PREFIX=/usr/local
  cmake --build /tmp/ada/build -j$(nproc)
  cmake --install /tmp/ada/build
  rm -rf /tmp/ada
fi

# Guard Qt 6.10+ Wayland plugin rename (exact same as linux-build.yml)
QT_CMAKE=/usr/src/tdesktop/cmake/external/qt/CMakeLists.txt
sed -i "s|plugins/platforms/\${qt_lib_prefix}qwayland-generic|plugins/platforms/\${qt_lib_prefix}qwayland\n        plugins/platforms/\${qt_lib_prefix}qwayland-generic|g" "$QT_CMAKE"
sed -i "s|\$<TARGET_OBJECTS:Qt\${QT_VERSION_MAJOR}::QWaylandEglPlatformIntegrationPlugin_init>|\$<\$<TARGET_EXISTS:Qt\${QT_VERSION_MAJOR}::QWaylandEglPlatformIntegrationPlugin_init>:\$<TARGET_OBJECTS:Qt\${QT_VERSION_MAJOR}::QWaylandEglPlatformIntegrationPlugin_init>>|g" "$QT_CMAKE"
sed -i "s|list(APPEND qt_libs_list \"\${qt_loc}/\${lib}\${qt_lib_suffix}\")|if (EXISTS \"\${qt_loc}/\${lib}\${qt_lib_suffix}\")\n            list(APPEND qt_libs_list \"\${qt_loc}/\${lib}\${qt_lib_suffix}\")\n        endif()|g" "$QT_CMAKE"

# Guard Boost 1.92+ header-only regex in newer centos_env
if [ ! -f /usr/local/lib/libboost_regex.a ] && [ ! -f /usr/local/lib64/libboost_regex.a ] && [ ! -f /usr/lib64/libboost_regex.so ]; then
  BOOST_CMAKE=/usr/src/tdesktop/cmake/external/boost/CMakeLists.txt
  sed -i "s|find_package(Boost COMPONENTS regex REQUIRED)|find_package(Boost REQUIRED)|g" "$BOOST_CMAKE"
  sed -i "s|target_link_libraries(external_boost_regex INTERFACE Boost::regex)|target_include_directories(external_boost_regex SYSTEM INTERFACE /usr/local/include)|g" "$BOOST_CMAKE"
fi

cd /usr/src/tdesktop/Telegram
./configure.sh \
  -DDESKTOP_APP_USE_PACKAGED=OFF \
  -DTDESKTOP_API_TEST=ON \
  -DDESKTOP_APP_DISABLE_CRASH_REPORTS=ON \
  -DDESKTOP_APP_DISABLE_AUTOUPDATE=ON
cmake --build /usr/src/tdesktop/out --config Release --target Telegram -- -j$(nproc)
'@ -replace "`r`n", "`n"

$BuildScriptPath = Join-Path $OutLinux "run_build.sh"
[System.IO.File]::WriteAllText($BuildScriptPath, $BuildScript + "`n", (New-Object System.Text.UTF8Encoding($false)))

docker run --rm --user root `
    -v "mawgram_linux_src:/usr/src/tdesktop" `
    -v "mawgram_linux_out2:/usr/src/tdesktop/out" `
    -v "mawgram_linux_ccache:/var/cache/ccache" `
    -v "${OutLinux}:/host_out" `
    -v "${LibsDummy}:/usr/src/Libraries" `
    -v "${TgOwtCompat}:/opt/tg_owt_compat" `
    -e CONFIG=Release `
    -e BUILD_BRANCH=$Branch `
    -e CCACHE_MAXSIZE=5G `
    $Image `
    /bin/bash /host_out/run_build.sh
if ($LASTEXITCODE -ne 0) { throw "Linux build failed" }

Write-Host "[3/3] Packaging MawGram-linux-x64.tar.gz..." -ForegroundColor Cyan
docker run --rm --user root `
    -v "mawgram_linux_src:/usr/src/tdesktop" `
    -v "mawgram_linux_out2:/usr/src/tdesktop/out" `
    -v "${OutLinux}:/host_out" `
    $Image `
    /bin/bash -c "bash /usr/src/tdesktop/packaging/linux/package.sh && cp -f /usr/src/tdesktop/out/MawGram-linux-x64.tar.gz /host_out/MawGram-linux-x64.tar.gz"
if ($LASTEXITCODE -ne 0) { throw "Linux packaging failed" }

$TarPath = Join-Path $OutLinux "MawGram-linux-x64.tar.gz"
if (-not (Test-Path $TarPath)) {
    throw "Archive not found: $TarPath"
}

$Hash = (Get-FileHash -Path $TarPath -Algorithm SHA256).Hash.ToLowerInvariant()
Write-Host "Built: $TarPath (SHA-256: $Hash)" -ForegroundColor Green

if ($ReleaseTag) {
    Write-Host "Uploading $TarPath to GitHub release $ReleaseTag..." -ForegroundColor Cyan
    gh release upload $ReleaseTag $TarPath --clobber
    if ($LASTEXITCODE -ne 0) { throw "gh release upload failed" }
    Write-Host "Uploaded to $ReleaseTag!" -ForegroundColor Green
}
