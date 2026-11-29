"""A v1 service module that is not a QPM, laid out as v1 loaded one.

Its one binding is named default, as QFw's MPI smoke service names its
own, and is none of the QPM's. On v2 it is served as an API of the
service's own, and the service keeps its own type.
"""

import defw
from defw_exception import DEFwNotFound

SERVICE_ID = 'plain:compat-test'
SERVICE_TYPE = 'test.compat.plain'


class Plain:
	def __init__(self, start=True):
		self.calls = 0

	def query(self):
		return {
			'service_name': 'Plain',
			'service_type': SERVICE_TYPE,
			'api_bindings': [{
				'binding_name': 'default',
				'client_module': 'api_v1_plain',
				'client_class': 'Plain',
				'service_module': self.__class__.__module__,
				'service_class': self.__class__.__name__,
				'version': 1,
			}],
			'selector': {'resources': ['Plain']},
			'properties': {'description': 'not a QPM'},
			'capability': {},
		}

	def repeat(self, text, times=2):
		self.calls += 1
		return {'text': text * times, 'calls': self.calls}

	def reserve(self, what=None):
		# A QPM types a method of this name. This one is the service's
		# own, and takes what its own API says it takes.
		return {'reserved': what}

	def fail(self, what):
		raise DEFwNotFound('no {} here'.format(what))

	def unlisted(self):
		# The API class does not declare this, so no caller reaches it.
		return 'reached'


svc_info = {
	'name': 'Plain',
	'module': __name__,
	'description': 'A v1 service that is not a QPM, for the compat test',
	'version': 1.0,
	'instance_mode': 'singleton',
}

service_classes = [Plain]


def initialize():
	defw.dirsvc.register_service(defw.me.my_endpoint(),
				     context={'service_id': SERVICE_ID})


def uninitialize():
	pass
