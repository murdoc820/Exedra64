# Releasing a version / Publicar una versión

**[English](#english) · [Español](#español)**

---

## English

### Once: signing key and secrets

The release key is in `%USERPROFILE%\.hyperplay\hyperplay-release.jks` and its data in
`%USERPROFILE%\.hyperplay\keystore.properties`. There are copies in the local project, ignored by
git: `signing/` (key + data) and `keystore.properties` in the root (used by Gradle).

> **Back up that folder** (USB, private cloud). If the key is lost, new versions can no longer be
> installed over the old ones: every user would have to uninstall.

Repository secrets (Settings → Secrets and variables → Actions):

| Name | Type | Value |
|---|---|---|
| `HP_KEYSTORE_BASE64` | secret | the `.jks` in base64 |
| `HP_KEYSTORE_PASSWORD` | secret | `storePassword` |
| `HP_KEY_ALIAS` | secret | `hyperplay` |
| `HP_KEY_PASSWORD` | secret | `keyPassword` |
| `HP_REPORT_URL` | variable | report Worker URL + `/report` (optional) |

To (re)load them from the local files, in Windows PowerShell from the repository root (values are
never printed). Use `--body`: piping a value (`... | gh secret set`) appends an invisible newline and
the password stops matching.

```powershell
$p = Get-Content keystore.properties | Where-Object { $_ -match '=' } | ForEach-Object { $k,$v = $_ -split '=',2; @{ $k.Trim() = $v.Trim() } }; $kp = @{}; $p | ForEach-Object { $kp += $_ }
gh secret set HP_KEYSTORE_BASE64 --body ([Convert]::ToBase64String([IO.File]::ReadAllBytes((Resolve-Path $kp.storeFile))))
gh secret set HP_KEYSTORE_PASSWORD --body $kp.storePassword; gh secret set HP_KEY_ALIAS --body $kp.keyAlias; gh secret set HP_KEY_PASSWORD --body $kp.keyPassword
```

The workflow refuses to publish an APK that is not signed with the release certificate.

### Each version

1. Update `CHANGELOG.md` (English and Spanish, under `## X.Y.Z`).
2. Tag and push:
   ```bash
   git tag v1.2.3
   git push origin v1.2.3
   ```
3. The **Release** workflow builds the signed APK (`versionCode` = 10000·major + 100·minor +
   patch) and publishes `Exedra64-v1.2.3-Snapdragon8Elite-arm64-v8a.apk` (the name always says
   the processor), its `.sha256` and the changelog section as notes.
4. On phones, Exedra64 detects it (on launch, at most every 6 h, or with
   **Settings → Check for updates**), downloads it, checks the SHA-256 and installs it on top.

### Manual release from a local machine

Use this when the CI signing secrets do not work. Before tagging, move the `## Unreleased` content of
`CHANGELOG.md` under `## X.Y.Z`. Then, in PowerShell from the repository root:

1. Build the signed APK (it is signed with `keystore.properties`; `versionCode` = 10000·major +
   100·minor + patch):
   ```powershell
   $env:HP_VERSION_NAME="X.Y.Z"; $env:HP_VERSION_CODE="<10000*major+100*minor+patch>"
   .\gradlew.bat testDebugUnitTest lintDebug assembleRelease
   ```
2. Name the APK and create its checksum (hash in lowercase, two spaces, file name):
   ```powershell
   $apk = "Exedra64-vX.Y.Z-Snapdragon8Elite-arm64-v8a.apk"
   Copy-Item app\build\outputs\apk\release\app-release.apk $apk
   "$((Get-FileHash $apk -Algorithm SHA256).Hash.ToLower())  $apk" | Set-Content "$apk.sha256" -Encoding ascii
   ```
3. Tag and push:
   ```bash
   git tag vX.Y.Z
   git push origin main
   git push origin vX.Y.Z
   ```
4. Create the release with the changelog section as notes (add `--prerelease` for betas):
   ```bash
   gh release create vX.Y.Z Exedra64-vX.Y.Z-Snapdragon8Elite-arm64-v8a.apk Exedra64-vX.Y.Z-Snapdragon8Elite-arm64-v8a.apk.sha256 --title "Exedra64 X.Y.Z" --notes-file <file-with-the-changelog-section>
   ```

### What an update keeps

It installs over the same package with the same signature: settings, folders, library art,
pending reports and everything on `/sdcard` (saves in `_HyperPlaySaves`) are kept. Each game's
translator cache (`_HyperPlaySaves/hypercache`) is tied to the build: a new version invalidates it
and it is rebuilt on first launch (code from two versions is never mixed). No update runs while a
game is paused in memory.

---

## Español

### Una vez: clave de firma y secretos

La clave de release está en `%USERPROFILE%\.hyperplay\hyperplay-release.jks` y sus datos en
`%USERPROFILE%\.hyperplay\keystore.properties`. Hay copias en el proyecto local, ignoradas por git:
`signing/` (clave + datos) y `keystore.properties` en la raíz (lo usa Gradle).

> **Haz una copia de seguridad de esa carpeta** (USB, nube privada). Si la clave se pierde, las
> nuevas versiones ya no se podrán instalar encima de las anteriores: cada usuario tendría que
> desinstalar.

Secretos del repositorio (Settings → Secrets and variables → Actions):

| Nombre | Tipo | Valor |
|---|---|---|
| `HP_KEYSTORE_BASE64` | secreto | el `.jks` en base64 |
| `HP_KEYSTORE_PASSWORD` | secreto | `storePassword` |
| `HP_KEY_ALIAS` | secreto | `hyperplay` |
| `HP_KEY_PASSWORD` | secreto | `keyPassword` |
| `HP_REPORT_URL` | variable | URL del Worker de informes + `/report` (opcional) |

Para (re)cargarlos desde los archivos locales, en Windows PowerShell desde la raíz del repositorio (los
valores nunca se muestran). Usa `--body`: pasar el valor con una tubería (`... | gh secret set`) añade
un salto de línea invisible y la contraseña deja de coincidir.

```powershell
$p = Get-Content keystore.properties | Where-Object { $_ -match '=' } | ForEach-Object { $k,$v = $_ -split '=',2; @{ $k.Trim() = $v.Trim() } }; $kp = @{}; $p | ForEach-Object { $kp += $_ }
gh secret set HP_KEYSTORE_BASE64 --body ([Convert]::ToBase64String([IO.File]::ReadAllBytes((Resolve-Path $kp.storeFile))))
gh secret set HP_KEYSTORE_PASSWORD --body $kp.storePassword; gh secret set HP_KEY_ALIAS --body $kp.keyAlias; gh secret set HP_KEY_PASSWORD --body $kp.keyPassword
```

El workflow se niega a publicar un APK que no esté firmado con el certificado de release.

### Cada versión

1. Actualiza `CHANGELOG.md` (inglés y español, bajo `## X.Y.Z`).
2. Etiqueta y sube:
   ```bash
   git tag v1.2.3
   git push origin v1.2.3
   ```
3. El workflow **Release** compila el APK firmado (`versionCode` = 10000·mayor + 100·menor +
   parche) y publica `Exedra64-v1.2.3-Snapdragon8Elite-arm64-v8a.apk` (el nombre siempre indica el
   procesador), su `.sha256` y la sección del changelog como notas.
4. En los teléfonos, Exedra64 lo detecta (al abrirse, como mucho cada 6 h, o con
   **Ajustes → Buscar actualizaciones**), lo descarga, comprueba el SHA-256 e instala por encima.

### Publicar a mano desde el PC

Úsalo cuando los secretos de firma del CI no funcionan. Antes de etiquetar, mueve el contenido de
`## Unreleased` de `CHANGELOG.md` bajo `## X.Y.Z`. Después, en PowerShell desde la raíz del
repositorio:

1. Compila el APK firmado (se firma con `keystore.properties`; `versionCode` = 10000·mayor +
   100·menor + parche):
   ```powershell
   $env:HP_VERSION_NAME="X.Y.Z"; $env:HP_VERSION_CODE="<10000*mayor+100*menor+parche>"
   .\gradlew.bat testDebugUnitTest lintDebug assembleRelease
   ```
2. Pon nombre al APK y crea su suma de comprobación (hash en minúsculas, dos espacios, nombre del
   archivo):
   ```powershell
   $apk = "Exedra64-vX.Y.Z-Snapdragon8Elite-arm64-v8a.apk"
   Copy-Item app\build\outputs\apk\release\app-release.apk $apk
   "$((Get-FileHash $apk -Algorithm SHA256).Hash.ToLower())  $apk" | Set-Content "$apk.sha256" -Encoding ascii
   ```
3. Etiqueta y sube:
   ```bash
   git tag vX.Y.Z
   git push origin main
   git push origin vX.Y.Z
   ```
4. Crea la release con la sección del changelog como notas (añade `--prerelease` para las betas):
   ```bash
   gh release create vX.Y.Z Exedra64-vX.Y.Z-Snapdragon8Elite-arm64-v8a.apk Exedra64-vX.Y.Z-Snapdragon8Elite-arm64-v8a.apk.sha256 --title "Exedra64 X.Y.Z" --notes-file <archivo-con-la-seccion-del-changelog>
   ```

### Qué conserva una actualización

Se instala sobre el mismo paquete con la misma firma: se mantienen ajustes, carpetas, arte de la
biblioteca, informes pendientes y todo lo de `/sdcard` (partidas en `_HyperPlaySaves`). La caché
del traductor de cada juego (`_HyperPlaySaves/hypercache`) va ligada al build: con una versión
nueva se invalida sola y se rehace en el primer arranque (no se mezcla código de dos versiones).
No se actualiza mientras hay un juego en pausa en memoria.
