# Maintainer: 清遥Singal
# Fork of fastcompmgr 0.6.1 by Tycho Kirchner.

pkgname=litecompmgr
pkgver=0.8.0
pkgrel=10
pkgdesc="A lightweight X11 compositor (fork of fastcompmgr) with working fades, fade-out snapshots and rounded corners."
arch=('x86_64')
url="https://github.com/ENTsSoftware/litecompmgr"
license=('MIT')
depends=('glibc' 'libx11' 'libxcomposite' 'libxdamage' 'libxfixes' 'libxrender')
source=("litecompmgr-$pkgver.tar.gz")
b2sums=('05b6c54fe3f1b3730ef9f8cecb66d6a9dd974bcda5785af744ebf33b19f523e5dc0cd1f1a951f3ae7082eed03238038b244e5534bb66afb9b19b0ffc12174d84')

build() {
  cd "$pkgname-$pkgver"
  make -j"$(nproc)"
}

package() {
  cd "$pkgname-$pkgver"
  install -Dm755 litecompmgr -t "$pkgdir/usr/bin"
  install -Dm644 litecompmgr.1 -t "$pkgdir/usr/share/man/man1"
  install -Dm644 LICENSE -t "$pkgdir/usr/share/licenses/$pkgname"
}
