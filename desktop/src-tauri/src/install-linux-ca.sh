# Invoked by pkexec through /bin/sh -ec after explicit dashboard approval.
# Use a new, root-owned file and keep existing certificates on refresh failure.
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH
if [ -x /usr/sbin/update-ca-certificates ]; then
    anchors=/usr/local/share/ca-certificates
    refresh=update-ca-certificates
elif [ -x /usr/bin/update-ca-trust ]; then
    anchors=/etc/pki/ca-trust/source/anchors
    refresh=update-ca-trust
else
    exit 1
fi
mkdir -p "$anchors"
tmp=$(mktemp "$anchors/.hardcharger.XXXXXXXX")
trap 'rm -f "$tmp"' EXIT
openssl x509 -inform PEM -outform PEM -out "$tmp"
name=$(sha256sum "$tmp")
dest="$anchors/hardcharger-${name%% *}.crt"
chmod 0644 "$tmp"
if [ -e "$dest" ]; then
    "$refresh"
else
    mv "$tmp" "$dest"
    "$refresh" || { rm -f "$dest"; "$refresh" || true; exit 1; }
fi
