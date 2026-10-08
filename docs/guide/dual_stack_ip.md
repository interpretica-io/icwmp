# Dual Stack IP in icwmp:

IPv4/IPv6 switch is done automatically in icwmp client. The CPE checks what's the suitable IP protocol (IPv4 or IPv6) to communicate with the ACS respecting those conditions:

- IPv6 has the priority in the connection
- if IPv6 is disabled in the CPE side, so the CPE will automatically switch to IPv4 as IP protocol for the communication with the ACS side.
- If the CPE is not able to communicate with the ACS using IPv6, so it switches automatically to IPv4 as an IP protocol.

This check is done in the beginning of the CWMP session respecting the following algorithm:

```mermaid
flowchart TD
	A[check if IPv6 is enabled in the CPE device] --> B{is enabled?}
	B -- no -->C[Select IPv4]
	B -- yes -->D[send an empty HTTP Request to the ACS side]
	D -->E{get response}
	E -- success response -->F[Select IPv6]
	E -- fail response -->C
```

While the CPE must prioritize the IPv6, so it starts by checking if IPv6 is working in the CPE, then sends a HTTP message to the ACS side through IPv6 before making the same test in IPv4.

### Dual Stack configuration

- cwmp.cpe.default_wan_interface: this is the interface name that is used to check the connection with IPv4/IPv6.

icwmpd resolves the l3 device of `cwmp.cpe.default_wan_interface` from `network.interface.<name> status` and binds all CWMP traffic (ACS sessions, file transfers and UDP lightweight notifications) to it. Until the l3 device is available, icwmpd keeps retrying and does not start a session.
