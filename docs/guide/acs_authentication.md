# ACS and file transfer authentication

## ACS session

icwmp authenticates to the ACS with `cwmp.acs.userid` and `cwmp.acs.passwd`, using HTTP basic or digest authentication as offered by the ACS in its 401 response. Credentials are not sent before the ACS asks for them, and digest is used when the ACS offers both.

TR-069 section 3.4.4 requires digest authentication when the connection is not protected by TLS. If the ACS URL is plain `http://` and the ACS offers only basic authentication, icwmp does not send the credentials. It logs the error below and the session fails:

```
ACS requested basic authentication over plain http, credentials not sent (TR-069 3.4.4)
```

To fix it, either enable digest authentication on the ACS or use an `https://` ACS URL, see [HTTPS configuration](./https_config.md).

If the ACS cannot be changed, setting `cwmp.acs.insecure_enable` to 1 allows basic authentication over plain http. The credentials are then sent in clear text and icwmp logs a warning on each such challenge:

```
ACS requested basic authentication over plain http, credentials sent in clear text (insecure_enable)
```

```bash
uci set cwmp.acs.insecure_enable='1'
ubus call uci commit '{"config":"cwmp"}'
```

`insecure_enable` also disables validation of the ACS certificate for `https://` URLs.

## File transfers

Download and Upload file transfers authenticate with the username and password given in the RPC, using basic or digest authentication. Other schemes such as NTLM or Negotiate are not used.
