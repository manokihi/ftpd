mkdir -p /tmp/ftp_home /tmp/ftp_client_work
./ftpd 21021 /tmp/ftp_home
cd /tmp/ftp_client_work
ftp 127.0.0.1 21021

mkdir testSplitName
mkdir testSplitName	# 550 error
