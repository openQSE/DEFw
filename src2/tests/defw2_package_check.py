#!/usr/bin/env python3
"""Can a project outside DEFw find an installed libdefw2?

It installs src2 from a build tree into a scratch prefix, and moves the
prefix somewhere else, as an install inside QFw's own prefix may move. A
program outside DEFw, tests/package, is then built against the moved
install three ways: with pkg-config alone, with CMake's find_package, and
with CMake's pkg_check_modules, the way qfw-slurm finds MUNGE. Each build
has the moved prefix to go on and nothing else, no path to Mochi's own
files, and each program runs with no library path.

	defw2_package_check.py --build DIR --cmake PATH --cc PATH \
		--pkg-config PATH
"""

import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
CONSUMER = os.path.join(HERE, 'package')

failures = []


def check(what, ok, detail=None):
	print('{:<62} {}'.format(what, 'ok' if ok else 'FAILED'))
	if not ok:
		failures.append(what)
		if detail:
			print('    ' + str(detail)[-3000:])


def run(argv, env, cwd=None):
	return subprocess.run(argv, capture_output=True, text=True, env=env,
			      cwd=cwd, timeout=600)


def find(top, name):
	for where, _dirs, files in os.walk(top):
		if name in files:
			return os.path.join(where, name)
	return None


def ran(program, env, what):
	"""Run a built consumer with no library path, and check it said so."""
	result = run([program], env)
	check(what, result.returncode == 0 and 'defw2 ' in result.stdout and
	      ' ran at ' in result.stdout, result.stdout + result.stderr)
	return result.stdout.strip()


def main(argv):
	parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
	parser.add_argument('--build', required=True,
			    help='the src2 build directory')
	parser.add_argument('--cmake', required=True)
	parser.add_argument('--cc', required=True)
	parser.add_argument('--pkg-config', required=True)
	args = parser.parse_args(argv)

	top = os.path.join(os.getcwd(), 'package-check')
	shutil.rmtree(top, ignore_errors=True)
	installed = os.path.join(top, 'installed')
	moved = os.path.join(top, 'moved')
	result = run([args.cmake, '-DCMAKE_INSTALL_PREFIX=' + installed, '-P',
		      os.path.join(args.build, 'cmake_install.cmake')], None)
	check('src2 installs into a scratch prefix', result.returncode == 0,
	      result.stdout + result.stderr)
	shutil.move(installed, moved)

	pc = find(moved, 'defw2.pc')
	config = find(moved, 'defw2Config.cmake')
	check('with defw2.pc and a CMake package',
	      pc is not None and config is not None and
	      find(moved, 'defw2Targets.cmake') is not None and
	      find(moved, 'defw2ConfigVersion.cmake') is not None,
	      (pc, config))
	if pc is None or config is None:
		print('PACKAGE CHECK FAILED')
		return 1

	# Only the moved install, and none of Mochi's own files.
	env = {key: value for key, value in os.environ.items()
	       if key not in ('LD_LIBRARY_PATH', 'PKG_CONFIG_PATH',
			      'CMAKE_PREFIX_PATH', 'LIBRARY_PATH', 'CPATH')}
	env['PKG_CONFIG_PATH'] = os.path.dirname(pc)

	def variable(name):
		got = run([args.pkg_config, '--variable=' + name, 'defw2'], env)
		return got.stdout.strip()
	libdir = variable('libdir')
	check('pkg-config finds the install where it was moved to',
	      os.path.realpath(variable('prefix')) == os.path.realpath(moved)
	      and os.path.isfile(os.path.join(libdir, 'libdefw2.so')) and
	      os.path.isfile(os.path.join(variable('includedir'), 'defw2',
					  'defw2.h')),
	      (variable('prefix'), libdir, variable('includedir')))
	flags = run([args.pkg_config, '--cflags', '--libs', 'defw2'], env)
	check('and gives the flags with no other package to find',
	      flags.returncode == 0 and '-ldefw2' in flags.stdout,
	      flags.stdout + flags.stderr)

	program = os.path.join(top, 'by-pkg-config')
	built = run([args.cc, os.path.join(CONSUMER, 'defw2_consumer.c'),
		     '-o', program, '-Wl,-rpath,' + libdir] +
		    flags.stdout.split(), env)
	check('a C program builds with pkg-config\'s flags alone',
	      built.returncode == 0, built.stdout + built.stderr)
	ran(program, env, 'and runs')

	for how, extra in (('find_package', []),
			   ('pkg_check_modules', ['-DDEFW2_BY_PKG_CONFIG=ON'])):
		build = os.path.join(top, 'by-' + how)
		configured = run([args.cmake, '-S', CONSUMER, '-B', build,
				  '-DCMAKE_C_COMPILER=' + args.cc,
				  '-DCMAKE_PREFIX_PATH=' + moved] + extra, env)
		built = run([args.cmake, '--build', build], env)
		check('a CMake project builds with {}'.format(how),
		      configured.returncode == 0 and built.returncode == 0,
		      configured.stdout + configured.stderr + built.stdout +
		      built.stderr)
		said = ran(os.path.join(build, 'defw2_consumer'), env,
			   'and runs')
	print('  ' + said)

	print('PACKAGE CHECK ' + ('FAILED' if failures else 'PASSED'))
	return 1 if failures else 0


if __name__ == '__main__':
	sys.exit(main(sys.argv[1:]))
