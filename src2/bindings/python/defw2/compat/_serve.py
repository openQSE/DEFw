"""Serving a v1 service module on DEFw v2.

v1 loaded a service module, a package with svc_info, service_classes,
initialize() and uninitialize(), called initialize(), made the service
class's one instance on the first call that reached it, and called
uninitialize() at shutdown. This does the same over a defw2.ServiceHost.

What the host serves follows from the service class. A QPM, a class that
runs circuits, is served as the QPM's six APIs through QPMAdapter, three
typed and three of documents alone. Any other service keeps its own
service type, and each binding it advertises from query() is an API of its
own: documents alone, on a provider of its own, as the API
<service type>.<binding name>.

The module registers itself, as QFw's services do from initialize(), through
defw.dirsvc.register_service. The host serves from the start under a
provisional service ID, and the registration names the record with the
service's own.
"""

import argparse
import importlib
import logging
import os
import re
import signal
import socket
import sys

from .._qpm import (
	API_QPM_ADMISSION,
	API_QPM_CONTROL,
	API_QPM_EXECUTION,
	QPM_APIS,
)
from .._service import ServiceHost
from . import _state, install
from ._adapter import QPMAdapter

log = logging.getLogger('defw2.compat')

SERVICE_TYPE = 'qfw.qpm'
# What v1 called a service that named no type.
OWN_SERVICE_TYPE = 'defw.service'
# The provider of the first of a service's own APIs. A client reads each
# binding's provider from the directory record, so it never guesses one.
OWN_PROVIDER = 32
# A binding's name is the last part of its API's name.
_BINDING_NAME = re.compile(r'[A-Za-z0-9_-]+\Z')


def _service_module(name):
	module = importlib.import_module(name)
	info = getattr(module, 'svc_info', None)
	classes = getattr(module, 'service_classes', None)
	if not isinstance(info, dict) or not classes:
		raise SystemExit('defw2-python: {} is not a v1 service module: it '
				 'needs svc_info and service_classes'.format(name))
	if len(classes) != 1:
		raise SystemExit('defw2-python: {} has {} service classes, and a '
				 'v2 host serves one'.format(name, len(classes)))
	mode = info.get('instance_mode', 'singleton')
	if mode != 'singleton':
		log.warning('%s asks for %s instances; v2 serves one', name, mode)
	return module, info, classes[0]


def _is_qpm(cls):
	"""Whether a service class is a QPM: one that runs circuits. It is
	told from the class, and no object is made to ask. A QPM can be
	costly to make, and making one may reach its device."""
	return any(callable(getattr(cls, method, None))
		   for method in ('async_run', 'sync_run'))


def _served(name, cls):
	"""(service type, API specs, own APIs by binding name) for a service
	class.

	A QPM is served as the QPM's six APIs, as it always was. Any other
	service is asked what it advertises, from an object made with
	start=False, as a registration asks, and each binding it names is an
	API of its own."""
	if _is_qpm(cls):
		return SERVICE_TYPE, list(QPM_APIS), {}
	try:
		advertisement = cls(start=False).query()
		bindings = [binding.get('binding_name')
			    for binding in advertisement['api_bindings']]
	except Exception as error:  # noqa: BLE001
		raise SystemExit(
			'defw2-python: {} is not a QPM and does not say what '
			'it serves: {!r}'.format(name, error))
	properties = advertisement.get('properties') or {}
	service_type = (advertisement.get('service_type') or
			properties.get('service_type') or OWN_SERVICE_TYPE)
	own = {}
	for binding in bindings:
		if not isinstance(binding, str) or \
		   not _BINDING_NAME.match(binding) or binding in own:
			raise SystemExit(
				'defw2-python: {} advertises a binding named {!r}, '
				'which cannot name an API of its own'.format(
					name, binding))
		own[binding] = '{}.{}'.format(service_type, binding)
	if not own:
		raise SystemExit('defw2-python: {} is not a QPM and advertises '
				 'no binding'.format(name))
	apis = [(api, OWN_PROVIDER + index)
		for index, api in enumerate(own.values())]
	return service_type, apis, own


def main(argv):
	parser = argparse.ArgumentParser(
		prog='defw2-python --serve',
		description='Serve a v1 service module on DEFw v2.')
	parser.add_argument('module')
	parser.add_argument('--execution-workers', type=int, default=4,
			    help='threads answering execution calls')
	parser.add_argument('--node-name')
	args = parser.parse_args(argv)

	_state.role = 'server'
	_state.node_name = args.node_name
	install()
	module, info, cls = _service_module(args.module)

	import defw
	defw.services.append((info['name'], module))

	provisional = os.environ.get('QFW_QPM_SERVICE_ID') or '{}:{}:{}'.format(
		args.module, socket.gethostname(), os.getpid())
	service_type, apis, own = _served(args.module, cls)
	host = ServiceHost(_state.runtime(), provisional, service_type,
			   apis=apis)
	_state.host = host
	workers = {
		API_QPM_CONTROL: 1,
		API_QPM_ADMISSION: 1,
		API_QPM_EXECUTION: args.execution_workers,
	}
	# A service's own API does its work, as execution does a QPM's.
	workers.update({api: args.execution_workers for api in own.values()})
	host.start(QPMAdapter(factory=cls, own_apis=own), workers=workers)
	log.info('serving %s at %s', args.module, host.address)

	def stop(signum, frame):
		_state.stopping.set()
	signal.signal(signal.SIGTERM, stop)
	signal.signal(signal.SIGINT, stop)

	try:
		initialize = getattr(module, 'initialize', None)
		if initialize is not None:
			initialize()
		while not _state.stopping.wait(0.5):
			pass
	finally:
		uninitialize = getattr(module, 'uninitialize', None)
		if uninitialize is not None:
			try:
				uninitialize()
			except Exception:  # noqa: BLE001
				log.exception('uninitializing %s', args.module)
		_state.close()
	return 0


if __name__ == '__main__':
	sys.exit(main(sys.argv[1:]))
