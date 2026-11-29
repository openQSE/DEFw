#!/usr/bin/env python3
"""A v1 client of a v1 service that is not a QPM, run on v2.

Run under defw2-python, against tests/compat/svc_v1_plain served by
defw2-python --serve and registered in the directory DEFW2_DIRSVC names:

	defw2-python defw2_compat_plain_client.py

It finds the service by name and connects to its one binding, as QFw's MPI
smoke test does, and calls the methods its v1 API class declares. On v2
they travel as documents over an API of the service's own.
"""

import sys

import defw_exception
from defw_app_util import (defw_connect_service_by_name,
			   defw_get_directory_service)

import defw2
from defw2.compat import _state

SERVICE_TYPE = 'test.compat.plain'

failures = []


def check(what, ok, detail=None):
	print('{:<62} {}'.format(what, 'ok' if ok else 'FAILED'))
	if not ok:
		failures.append(what)
		if detail is not None:
			print('    ' + str(detail)[:2000])


def raised(call):
	try:
		return ('answered', call())
	except Exception as error:  # noqa: BLE001
		return (type(error).__name__, str(error))


def main():
	dirsvc = defw_get_directory_service()
	apis = defw_connect_service_by_name(dirsvc, 'Plain', timeout=20,
					    binding_name='default')
	check('the service resolves by name, to its one binding',
	      len(apis) == 1, apis)
	api = apis[0]

	got = api.repeat('ab', 3)
	check('a method of its own API answers',
	      got == {'text': 'ababab', 'calls': 1}, got)
	got = api.repeat(text='ab')
	check("and an argument left out takes the service's default",
	      got == {'text': 'abab', 'calls': 2}, got)
	got = api.reserve('room')
	check('a method a QPM types is the service\'s own here',
	      got == {'reserved': 'room'}, got)
	got = raised(lambda: api.fail('thing'))
	check('what the service raises comes back as its v1 exception',
	      got[0] == 'DEFwNotFound' and 'msg: no thing here' in got[1] and
	      isinstance(defw_exception.DEFwNotFound('x'),
			 defw_exception.DEFwError), got)
	got = raised(api.absent)
	check('a method the service lacks is refused',
	      got[0] != 'answered' and 'absent' not in got[0], got)

	resolved = dirsvc.resolve_services(service_name='Plain')
	record = resolved[0]['service_record'] if resolved else {}
	check('its v1 record keeps its own type and binding',
	      record.get('service_type') == SERVICE_TYPE and
	      [b.get('binding_name') for b in record.get('api_bindings', [])]
	      == ['default'], record)

	rt = _state.runtime()
	with defw2.Directory(rt, rt.dirsvc) as v2:
		found = v2.resolve(service_type=SERVICE_TYPE)
		as_qpm = [r for r in v2.resolve(service_type='qfw.qpm')
			  if r['service_id'] == record.get('service_id')]
	bindings = [(b['binding_name'], b['api_id'])
		    for b in (found[0]['bindings'] if found else [])]
	check('its v2 record has one API, the service\'s own',
	      bindings == [('default', SERVICE_TYPE + '.default')], found)
	check('and it is not registered as a QPM', as_qpm == [], as_qpm)

	if found:
		api_id = found[0]['bindings'][0]['api_id']
		provider = found[0]['bindings'][0]['provider_id']
		with defw2.QPM(rt, bindings={api_id: (found[0]['address'],
						      provider)}) as client:
			got = raised(lambda: client.document(api_id,
							     'unlisted'))
		check('a method its API class does not declare is not '
		      'reachable', got[0] == 'DefwError' and
		      'unlisted' in got[1], got)

	print('COMPAT PLAIN CLIENT ' + ('FAILED' if failures else 'PASSED'))
	return 1 if failures else 0


if __name__ == '__main__':
	sys.exit(main())
