#!/usr/bin/env bash
# Build the stack DEFw runs on into one prefix: libfabric, Argobots, Mercury
# and Margo, at the versions docs/design_v2.md lists in Appendix B.
#
#   build-mochi.sh PREFIX
#
# CI runs this and caches PREFIX. It also serves anyone with neither Spack nor
# the QFw-SLURM-Cluster image: afterwards put PREFIX/lib/pkgconfig on
# PKG_CONFIG_PATH and build DEFw.
#
# The recipe is the one the QFw-SLURM-Cluster image uses, without Mercury's
# performance tests. It needs a C compiler, CMake, make, pkg-config, curl,
# bzip2 and json-c's development files.
set -euo pipefail

if [ "$#" -ne 1 ]; then
	echo "usage: $(basename "$0") PREFIX" >&2
	exit 2
fi
mkdir -p "$1"
PREFIX="$(cd "$1" && pwd)"

LIBFABRIC_VERSION=2.3.1
LIBFABRIC_SHA256=2e939f17ce4d30a999d0445f741d3055b19dfd894eff70450e23470fe774f35a
ARGOBOTS_VERSION=1.2
ARGOBOTS_SHA256=1c056429d9c0a27c041d4734f6318b801fc2ec671854e42c35251c4c7d0d43e1
MERCURY_VERSION=2.4.1
MERCURY_SHA256=8a372416f3fca28d402ac7f7b73f0a7dd5d4b88785281ad9e6076e105e4840b9
MARGO_VERSION=0.24.4
MARGO_SHA256=2dcf456b6aa4ee65f30a08a1bfa6d59602657e555074b91760fef893d7afbcf1

jobs="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)"
work="$(mktemp -d)"
trap 'rm -rf "${work:?}"' EXIT
cd "${work}"
export PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig${PKG_CONFIG_PATH:+:${PKG_CONFIG_PATH}}"

curl -fsSL -o libfabric.tar.bz2 \
	"https://github.com/ofiwg/libfabric/releases/download/v${LIBFABRIC_VERSION}/libfabric-${LIBFABRIC_VERSION}.tar.bz2"
curl -fsSL -o argobots.tar.gz \
	"https://github.com/pmodels/argobots/releases/download/v${ARGOBOTS_VERSION}/argobots-${ARGOBOTS_VERSION}.tar.gz"
curl -fsSL -o mercury.tar.bz2 \
	"https://github.com/mercury-hpc/mercury/releases/download/v${MERCURY_VERSION}/mercury-${MERCURY_VERSION}.tar.bz2"
curl -fsSL -o margo.tar.gz \
	"https://github.com/mochi-hpc/mochi-margo/archive/refs/tags/v${MARGO_VERSION}.tar.gz"
printf '%s  %s\n' \
	"${LIBFABRIC_SHA256}" libfabric.tar.bz2 \
	"${ARGOBOTS_SHA256}" argobots.tar.gz \
	"${MERCURY_SHA256}" mercury.tar.bz2 \
	"${MARGO_SHA256}" margo.tar.gz \
	| sha256sum -c -

mkdir libfabric argobots mercury margo
tar --no-same-owner -xjf libfabric.tar.bz2 -C libfabric --strip-components=1
tar --no-same-owner -xzf argobots.tar.gz -C argobots --strip-components=1
tar --no-same-owner -xjf mercury.tar.bz2 -C mercury --strip-components=1
tar --no-same-owner -xzf margo.tar.gz -C margo --strip-components=1

echo "== libfabric ${LIBFABRIC_VERSION}"
(
	cd libfabric
	./configure --prefix="${PREFIX}" > configure.log
	make -j"${jobs}" > make.log
	make install > install.log
)

# Argobots 1.2 reports itself as 1.2rc1: upstream never moved version.m4.
echo "== Argobots ${ARGOBOTS_VERSION}"
(
	cd argobots
	./configure --prefix="${PREFIX}" \
		--enable-perf-opt --disable-debug --disable-valgrind > configure.log
	make -j"${jobs}" > make.log
	make install > install.log
)

# Mercury as Spack's default package configures it: the OFI and
# shared-memory plugins and its bundled Boost preprocessor headers.
echo "== Mercury ${MERCURY_VERSION}"
cmake -S mercury -B mercury-build \
	-DCMAKE_BUILD_TYPE=RelWithDebInfo \
	-DCMAKE_INSTALL_PREFIX="${PREFIX}" \
	-DCMAKE_INSTALL_LIBDIR=lib \
	-DCMAKE_INSTALL_RPATH="${PREFIX}/lib" \
	-DCMAKE_INSTALL_RPATH_USE_LINK_PATH=ON \
	-DCMAKE_PREFIX_PATH="${PREFIX}" \
	-DBUILD_SHARED_LIBS=ON \
	-DBUILD_TESTING=OFF \
	-DMERCURY_USE_BOOST_PP=ON \
	-DMERCURY_USE_SYSTEM_BOOST=OFF \
	-DMERCURY_USE_CHECKSUMS=ON \
	-DMERCURY_USE_SYSTEM_MCHECKSUM=OFF \
	-DMERCURY_USE_XDR=OFF \
	-DNA_USE_OFI=ON \
	-DNA_USE_SM=ON > mercury-configure.log
cmake --build mercury-build --parallel "${jobs}" > mercury-build.log
cmake --install mercury-build > mercury-install.log

echo "== Margo ${MARGO_VERSION}"
cmake -S margo -B margo-build \
	-DCMAKE_BUILD_TYPE=RelWithDebInfo \
	-DCMAKE_INSTALL_PREFIX="${PREFIX}" \
	-DCMAKE_INSTALL_LIBDIR=lib \
	-DCMAKE_INSTALL_RPATH="${PREFIX}/lib" \
	-DCMAKE_INSTALL_RPATH_USE_LINK_PATH=ON \
	-DCMAKE_PREFIX_PATH="${PREFIX}" > margo-configure.log
cmake --build margo-build --parallel "${jobs}" > margo-build.log
cmake --install margo-build > margo-install.log

pkg-config --exists libfabric argobots
test "$(pkg-config --modversion mercury)" = "${MERCURY_VERSION}"
test "$(pkg-config --modversion margo)" = "${MARGO_VERSION}"
test -x "${PREFIX}/bin/margo-info"
echo "Mochi stack in ${PREFIX}: libfabric $(pkg-config --modversion libfabric)," \
	"Argobots $(pkg-config --modversion argobots)," \
	"Mercury $(pkg-config --modversion mercury)," \
	"Margo $(pkg-config --modversion margo)"
