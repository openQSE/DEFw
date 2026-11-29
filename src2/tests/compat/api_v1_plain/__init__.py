"""The v1 API class of the service that is not a QPM, as a v1 service-apis
module declared one: v1's signatures and empty bodies."""

from defw_remote import BaseRemote


class Plain(BaseRemote):
	def repeat(self, text, times=2):
		pass

	def reserve(self, what=None):
		pass

	def fail(self, what):
		pass

	def absent(self):
		# Declared here and missing from the service.
		pass
