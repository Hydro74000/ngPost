<img align="left" width="80" height="80" src="https://raw.githubusercontent.com/Hydro74000/ngPost/master/src/resources/icons/ngPost.png" alt="ngPost">

# ngPost v5.8

[Voici une invitation pour le serveur Discord de ngPost](https://discord.gg/qPcJ9KcYka), n'hésitez pas à le rejoindre si vous avez des questions ou si vous voulez tester les nouveautés des versions unstable avant leur sortie ;)<br/>
<br/>

ngPost est un posteur pour Usenet en ligne de commande ou via une interface graphique développé en C++17/Qt6.<br/>
Il a été conçu pour être le plus rapide possible et offrir toutes les fonctionnalités utiles pour poster facilement et en toute sécurité.<br/>
<br/>
Voici la liste des principales fonctionnalités et atouts de ngPost:
  - **compression** (utilisant rar en tant qu'application externe) et **génération des par2** avant de poster!
  - **scan de dossier(s)** afin de poster chaque fichier/dossier individuellement après les avoir compressés
  - **surveillance de dossier(s)** afin de poster chaque nouveau fichier/dossier individuellement après les avoir compressés
  - **parallélisation de l'upload avec le packing du Post suivant**
  - **suppression automatique** des fichiers/dossiers une fois postés (uniquement avec --auto et --monitor)
  - génération du **fichier nzb**, historique SQLite des posts, import CSV legacy et régénération de NZB depuis l'historique
  - **reprise de post** après échec ou perte réseau, avec suivi article par article
  - **mode invisible**: obfuscation complète des Articles : impossible de (re)trouver un post sans avoir le fichier nzb
  - **exécution d'une commande ou un script une fois les nzb générés**
  - possibilité **d'éteindre l'ordinateur** lorsque tous les posts sont finis
  - tunnel **VPN Linux et Windows intégré** pour les connexions NNTP de ngPost uniquement, avec OpenVPN ou WireGuard et activation par serveur
  - multi-langues (Français, Allemand, Anglais, Chinois, Espagnol, Néerlandais, Portugais)
  - ...

![ngPost v5.6 en cours de transfert multi-onglets](https://raw.githubusercontent.com/Hydro74000/ngPost/master/pics/ngPost_v5.6_posting_fr.png)


[Les versions pour chacun des OS sont disponibles ici](https://github.com/Hydro74000/ngPost/releases), pour Linux 64 bits, Windows 64 bits et macOS. Aucun paquet Raspbian récent n'est actuellement produit.


### Fichier de configuration

Tout d'abord il vous faut éditer le fichier de configuration, basez vous [sur cette version FR](ngPost_fr.conf).
  - sous Windows : `%LOCALAPPDATA%\ngPost\ngPost.conf`
  - sous Linux : `$XDG_CONFIG_HOME/ngPost/ngPost.conf` (ou `~/.config/ngPost/ngPost.conf`)
  - sous macOS : `~/Library/Application Support/ngPost/ngPost.conf`

Si vous utilisez l'interface graphique, lancez l'application, changez la langue, ajoutez vos serveurs, indiquez tous les champs puis cliquer sur "sauver"

Sinon vous pouvez éditer le fichier à la main. Il vous faut remplir:
  - nzbPath (dossier de destination par défaut pour les fichiers nzb)
  - inputDir (surtout pour l'IHM, commentez le)
  - POST_HISTORY (Fichier historique des posts)
  - POST_DB (base SQLite d'historique structuré, par défaut dans le dossier de configuration)
  - HISTORY_STORE_PASSWORDS (true par défaut; stocke les mots de passe d'archive en clair pour permettre la régénération NZB)
  - groups (liste des groupes sur lesquels vous postez)
  - TMP_DIR (dossier temporaire pour les archives et par2)
  - RAR_PATH (chemin d'accès complet de l'éxécutable RAR ou 7zip)
  - VPN_AUTO_CONNECT, VPN_ACTIVE_PROFILE et une section vpn_profile si vous utilisez le tunnel VPN intégré
  - useVpn dans chaque section Server pour indiquer si ce serveur doit passer par le VPN
  - la ou les sections Server

Facultatif, si un index Usenet vous réclame une fiche pour chaque post :
  - POST_INFO_TEMPLATE (votre modèle de fiche : ngPost ne connaît aucun format
    d'index, vous lui donnez le modèle, il remplit les trous)
  - POST_INFO_OUTPUT (où écrire la fiche, par défaut à côté du nzb)

Des modèles prêts à copier sont dans le dossier [templates/](templates/),
et le guide complet pour débuter est sur le wiki : [Fiches de post](https://github.com/Hydro74000/ngPost/wiki/Post-Info-Files-fr).


### En ligne de commande
<pre>
Syntaxe: ngPost (options)* (-i <file or folder> | --auto <folder> | --monitor <folder>)+
	--help             : Aide: afficher la syntaxe
	-v or --version    : version de l'application
	-c or --conf       : utilisation d'un fichier de configuration autre que celui du dossier ngPost propre à l'utilisateur
	--disp_progress    : affichage de la progression en ligne de commande: NONE (défaut), BAR (barre de progression) ou FILES (log à chaque upload de fichier)
	-d or --debug      : display extra information
	--fulldebug        : display full debug information
	-l or --lang       : langue de l'application (EN, FR, ES, DE, NL, PT ou ZH)
	--check            : check nzb file (if articles are available on Usenet) cf https://github.com/mbruel/nzbCheck
	-q or --quiet      : quiet mode (no output on stdout)

// historique SQLite, reprise et régénération NZB
	--history          : liste l'historique structuré des posts
	--history-show     : détail d'un post historisé (alias --history_show)
	--history-import-csv: import explicite d'un ancien POST_HISTORY csv (alias --history_import_csv)
	--regenerate-nzb   : régénère un NZB depuis l'historique vers stdout ou -o fichier (alias --regenerate_nzb)
	--include-password : inclut le mot de passe d'archive stocké dans un NZB régénéré ou une fiche exportée
	--resume-list      : liste les posts reprenables, option --json disponible (alias --resume_list)
	--resume-check     : diagnostique un post reprenable (alias --resume_check)
	--resume-post      : reprend un ou plusieurs ids séparés par virgule, avec --dry-run ou --yes (alias --resume_post)
	--resume-all       : reprend tous les posts reprenables avec --yes, ou simule avec --dry-run (alias --resume_all)
	--resume-abandon   : marque un post incomplet comme abandonné avec --yes (alias --resume_abandon)
	--resume-purge     : purge les données techniques de reprise avec --yes (alias --resume_purge)
	--post_db          : chemin de la base SQLite d'historique

// post automatique (scan et/ou surveillance du dossier auto)
	--auto             : Scan du dossier en paramètre et post de chaque fichier/dossier individuellement. L'option de compression est obligatoire
	--monitor          : Surveillance du dossier en paramètre et post de chaque nouveau fichier/dossier. L'option de compression est obligatoire
	--rm_posted        : supression des fichiers/dossiers une fois postés. Uniquement avec les option --auto ou --monitor.

// post rapide (plusieurs fichiers ou dossiers)
	-i or --input      : fichier(s) ou dossier(s) à poster. Post rapide. Si dossier, son contenu sera posté (sans recursivité)
	-o or --output     : chemin complet du fichier nzb
	-x or --obfuscate  : obfuscation des Articles. ATTENTION, avec cette option, il est impossible de (re)trouver un post sans le fichier nzb
	--obfuscate_filename : renomme les fichiers source avec un nom aléatoire avant de les compresser, ainsi l'archive ne porte pas le nom d'origine (à utiliser avec --compress). Équivaut à `obfuscate = filename` dans la configuration
	-g or --groups     : liste de newsgroup où poster (séparés par une virgule et sans espaces)
	-m or --meta       : extra metadata (typiquement "password=azerty42"). pour poster des archives avec mot de passe (fait avant ngPost)
	-f or --from       : posteur si vous ne voulez pas un généré aléatoirement
	-a or --article_size: article size (default one: 716800)
	-z or --msg_id     : msg id signature, after the @ (default one: ngPost)
	-r or --retry      : number of time we retry to an Article that failed (default: 5)
	-t or --thread     : nombre de Threads (les connexions sont distribuées parmis eux)
	--gen_from         : generate a new random email for each Post (--auto or --monitor)

// pour la compression et le support des fichiers par2
	--tmp_dir          : dossier temporaire où les archives sont crées ainsi que les par2
	--rar_path         : chemin d'accès complet de l'exécutable RAR
	--rar_size         : taille en Mo des volumes RAR (0 équivalent à un seul fichier RAR)
	--rar_max          : nombre maximum de volumes RAR
	--par2_pct         : pourcentage de redondance des fichiers par2. (0 équivaut à pas de génération de par2)
	--par2_path        : chemin d'accès complet de l'application par2 ou alternative (parpar, multipar...)
	--auto_compress    : compress inputs with random name and password and generate par2 (equivalent of --compress --gen_name --gen_pass --gen_par2)
	--compress         : compress inputs using RAR or 7z
	--gen_par2         : génération des fichiers par2 (avec --compress)
	--rar_name         : nom des archives (avec --compress)
	--rar_pass         : mot de passe de l'archive (avec --compress)
	--gen_name         : génération aléatoire du nom de l'archive (avec --compress)
	--gen_pass         : génération aléatoire du mot de passe de l'archive (avec --compress)
	--length_name      : length of the random RAR name (to be used with --gen_name), default: 17
	--length_pass      : length of the random RAR password (to be used with --gen_pass), default: 13

// il est possible de fournir plusieurs serveurs via l'option -S et/ou un UNIQUE serveur avec les paramètres séparés (ils écraseront ceux présent dans le fichier de configuration)
	-S or --server     : NNTP serveur suivant le format (&lt;user&gt;:&lt;pass&gt;@@@)?&lt;host&gt;:&lt;port&gt;:&lt;nbCons&gt;:(no)?ssl
	-h or --host       : serveur NNTP (DNS ou IP)
	-P or --port       : port du serveur NNTP
	-s or --ssl        : cryptage SSL
	-u or --user       : nom d'utilisateur du serveur NNTP
	-p or --pass       : mot de passe du serveur NNTP
	-n or --connection : nombre de connexions du serveur NNTP


Exemples:
  - surveillance d'un dossier: ngPost --monitor /Downloads/testNgPost --rm_posted --compress --gen_par2 --gen_name --gen_pass --rar_size 42 --disp_progress files
  - post automatique: ngPost --auto /Downloads/testNgPost --compress --gen_par2 --gen_name --gen_pass --rar_size 42 --disp_progress files
  - avec compression, obfuscation, password et par2: ngPost -i /tmp/file1 -i /tmp/folder1 -o /nzb/myPost.nzb --compress --gen_name --gen_pass --gen_par2
  - avec fichier de configuration: ngPost -c ~/.config/ngPost/ngPost.conf -m "password=qwerty42" -f ngPost@nowhere.com -i /tmp/file1 -i /tmp/file2 -i /tmp/folderToPost1 -i /tmp/folderToPost2
  - avec les paramètres d'UN serveur:  ngPost -t 1 -m "password=qwerty42" -m "metaKey=someValue" -h news.newshosting.com -P 443 -s -u user -p pass -n 30 -f ngPost@nowhere.com  -g "alt.binaries.test,alt.binaries.test2" -a 64000 -i /tmp/folderToPost -o /tmp/folderToPost.nzb

Si vous ne fournissez pas le fichier de sortie (nzb file avec l'option -o), il sera créé dans le dossier par défaut nzbPath avec le nom du premier fichier ou dossier donné dans la ligne de commande.
donc pour le second exemple ci-dessus, le nom du nzb serait: /tmp/file1.nzb
</pre>

Donc en gros il y a 3 façons de l'utiliser:
  - le mode surveillance de dossier **--monitor**: ngPost ce mets plus ou moins en mode deamon, vous pouvez d'ailleurs le lancer en arrière plan. Vous lui indiquez un ou des dossiers à surveiller et dès que vous y déplacerez u copierez un fichier ou un dossier, il sera alors automatiquement posté. Selon les options, la compression, nom et mot de passe aléatoire seront effectués avant le post. Dans le fichier de configuration, vous pouvez aussi utiliser les mots clefs MONITOR_EXTENSIONS et MONITOR_IGNORE_DIR pour limiter les extensions des fichiers à poster et ne pas poster les dossiers.

  - le mode automatique **--auto**: chaque fichier/dossier sera posté de manière indépendante. Il est possible d'utiliser --auto et --monitor sur un même dossier car --monitor ne postera pas les fichiers actuels du dossier mais uniquement les nouveaux fichiers que vous y ajouterez ;)

  - le mode classique **-i (fichier|dossier)**. À noter qu'avec cette option le dossier ne sera pas posté de façon récursive si vous n'utilisez pas la compression (--compress). Le but étant d'utiliser cette option si vous avez déjà fait la compression et la génération de par2 avec votre script externe et donc que vous utilisez ngPost en tant que simple posteur.



### L'interface graphique
Une fois les parties Serveurs et Paramètres remplies, on remarque un système d'onglet en dessous.<br/>
2 sont statiques:
  - Post Rapide: pour poster simplement un ou plusieurs fichiers
  - Post Auto: pour générer des Post Rapides ou surveiller un ou plusieurs dossiers
L'onglet **Nouveau** permet de créer d'autres Post Rapides.<br />
À noter que vous pouvez faire un click droit sur les onglets et vous avez l'option **Fermer tous les onglets des Posts finis**<br/>

L'onglet **Historique** regroupe trois sous-onglets :

![Historique ngPost v5.6](https://raw.githubusercontent.com/Hydro74000/ngPost/master/pics/ngPost_v5.6_history_fr.png)

**Sous-onglet Historique** (recherche, filtres, détail)
- Recherche par nom, chemin NZB ou nom d'archive.
- Filtres : statut, présence d'un mot de passe, présence d'erreurs, plage de dates, newsgroup.
- Sélectionner une ligne affiche le détail complet (fichiers, articles, vitesse, archive, chemin NZB).
- Actions : **Régénérer le NZB** (avec option d'inclure le mot de passe stocké), **Copier le mot de passe**, **Purger le mot de passe**, **Ouvrir l'emplacement du NZB** (ouvre le gestionnaire de fichiers), **Supprimer l'entrée**.
- Export de tout l'historique au format CSV.

**Sous-onglet Statistiques** (chronologie, par groupe, top posts)
- Filtre par période (7/30/90 derniers jours, cette année, tout) et par newsgroup.
- *Chronologie* : volume (Mo) et articles échoués par jour sous forme de graphique en barres.
- *Par groupe* : nombre de posts par newsgroup sous forme de graphique en barres.
- *Top posts* : les 20 posts les plus volumineux.

**Sous-onglet Reprise** (centre de reprise)
- Liste tous les posts pouvant être repris (totalement ou partiellement).
- Sélection multiple : appliquer les actions sur plusieurs posts à la fois.
- Détail par ligne : état de reprise (resumable, partiellement resumable ou non resumable), compteurs d'articles (postés / en attente / échoués / inconnus).
- Actions : **Reprendre** (reposte les articles manquants), **Abandonner** (conserve l'entrée historique mais retire du centre de reprise), **Purger les données de reprise** (supprime le suivi d'articles, l'entrée historique est conservée), **Ignorer (session)** (masque de la vue jusqu'au redémarrage).
- Une bannière en haut de l'onglet Historique signale les posts reprenables et propose un lien direct vers le sous-onglet Reprise.

La reprise repose sur la base SQLite : les articles confirmés par le serveur sont conservés, les articles `failed`, `pending` ou `unknown` sont repostés avec de nouveaux Message-ID. Les articles `unknown` correspondent aux cas où la connexion a été coupée avant confirmation serveur ; l'ancien Message-ID reste dans l'historique technique et n'est pas utilisé dans le NZB final. Pour les posts compressés, les archives/par2 temporaires doivent encore exister ; pour les fichiers non compressés, chemin, taille et date de modification doivent correspondre.

#### le tunnel VPN intégré (Linux et Windows):

Le bouton **VPN...** ouvre les paramètres du tunnel VPN. Cette fonctionnalité est disponible sous Linux et Windows et permet de faire passer seulement les connexions NNTP de ngPost par un tunnel OpenVPN ou WireGuard, sans modifier la route par défaut du système et sans impacter les autres applications.<br/>

![Configuration VPN](https://raw.githubusercontent.com/Hydro74000/ngPost/master/pics/ngPost_v5.6_vpn_fr.png)

La première utilisation nécessite l'installation du helper privilégié via **Install**. L'installation passe par `pkexec`/Polkit, installe les scripts dans `/var/lib/ngpost` et crée une règle Polkit limitée à l'utilisateur courant et au helper VPN de ngPost. Une fois installé, les boutons **Connect** et **Disconnect** ne redemandent plus le mot de passe.<br/>

Ensuite:
  - choisissez le backend **OpenVPN** ou **WireGuard**
  - sélectionnez le fichier de configuration VPN (`.ovpn`, `.conf`, ...)
  - cochez **Use VPN** uniquement sur les serveurs NNTP qui doivent passer par le tunnel
  - cochez **Auto-connect VPN when a job starts** si vous voulez que ngPost démarre le tunnel automatiquement au lancement d'un post

Quand un serveur est marqué **Use VPN**, ngPost lie ses sockets NNTP à l'adresse IP du tunnel. Si le VPN est requis mais indisponible, ngPost refuse de poster ou de vérifier les articles via ce serveur plutôt que de sortir hors VPN. Le tunnel démarré automatiquement est arrêté après un court délai lorsque la file de posts est vide.<br/>

Le tunnel intégré est exclusif à la machine. En CLI, ngPost attend par défaut cinq minutes que le bail soit libéré et affiche les PID du propriétaire ; l'IHM ne vole jamais le bail. Sous Linux, l'état de session vit uniquement dans `/run` et une ressource sans propriétaire v2 n'est jamais supprimée automatiquement. Pendant une reprise VPN, aucun nouvel article n'est envoyé. Un article sans réponse NNTP définitive devient `unknown` et reste reprenable, tandis qu'une pause demandée par l'utilisateur n'est jamais annulée automatiquement.<br/>

Si ngPost signale des ressources VPN non attribuées, vérifiez d'abord qu'aucune autre instance — y compris une ancienne version — n'est en train de poster. Le nettoyage CLI explicite est `ngPost --vpn-cleanup-unattributed --yes` et peut interrompre un tunnel hérité encore actif. Les identifiants OpenVPN sont transmis au helper privilégié par son entrée standard et ne sont matérialisés que dans le répertoire de session `/run` protégé.<br/>

Les clefs de configuration correspondantes sont:
<pre>
VPN_AUTO_CONNECT = false
VPN_ACTIVE_PROFILE = Mon VPN
VPN_LEASE_WAIT_MINUTES = 5
VPN_RECOVERY_MAX_ATTEMPTS = 0

[vpn_profile]
name = Mon VPN
backend = openvpn
config_file = profil.ovpn
has_auth = false

[server]
useVpn = true
</pre>

`VPN_LEASE_WAIT_MINUTES` est réservé au CLI (`0..1440`, `0` échoue immédiatement). `VPN_RECOVERY_MAX_ATTEMPTS` vaut `0` pour une reprise illimitée ou `1..1000` pour borner le run. Dans un conteneur Linux, le VPN exige un `/run` en tmpfs, par exemple `--tmpfs /run:rw,nosuid,nodev,mode=755` ; sinon ngPost échoue avant toute commande réseau.<br/>


#### le Post Rapide:
 
![ngPost v5.6 - Post Rapide au repos](https://raw.githubusercontent.com/Hydro74000/ngPost/master/pics/ngPost_v5.6_fr.png)

C'est assez intuitif... Ajoutez des fichiers / dossiers dans la liste en:
  - cliquant sur les boutons **Choisir Fichiers** ou **Choisir Dossier**
  - faisant un click droit (pour ajouter des fichiers) sur la zone de la liste
  - en drag and drop (glisser déposer depuis un explorateur)
  - le copiant / collant des fichiers (marche sous Linux, pas certain sous Windows)

Choisissez si vous voulez compresser, générer les par2,...
Puis il suffit de cliquer sur **Poster Fichiers**


#### le mode auto:

![ngPost_v5.6](https://raw.githubusercontent.com/Hydro74000/ngPost/master/pics/ngPost_v5.6_auto_fr.png)

- choisissez le **Dossier auto** (par défaut, c'est le inputDir du fichier de configuration)
- cliquez sur **Scanner**
- supprimez les fichiers du dossiers que vous ne souhaitez pas poster. (sélection dans la liste et touche SUPPR ou BackSpace du clavier)
- choisissez les options de compression / par2
- cochez ou non l'option **lancer tous les posts**
- cliquez sur **Créer Posts**

Des onglets de Posts Rapides seront alors créer. Ils seront démarrés automatiquement si vous avez coché l'option.<br/>
L'interface graphique sautera sur le Post Rapide courant.<br/>
À noter que vous pouvez faire un click droit sur les onglets et vous avez l'option **Fermer tous les onglets des Posts finis**<br/>


#### le mode surveillance:

![ngPost_v5.6](https://raw.githubusercontent.com/Hydro74000/ngPost/master/pics/ngPost_v5.6_auto_fr.png)

- choisissez le **Dossier auto** (par défaut, c'est le inputDir du fichier de configuration)
- choisissez le **filtre sur les extensions** (ex: mp4,mkv,avi sans espaces) et si vous voulez poster les dossiers
- choisissez les options de compression / par2
- cliquez sur **Surveiller Dossier**

ngPost est alors en attente et dès que vous copierez ou déplacerez un fichier/dossier dans ce dossier Auto, alors il sera posté.<br/>
Vous pouvez ajouter d'autres dossiers de surveillance en cliquant sur le bouton **+** à côté du **Dossier auto**<br/>
Vous pouvez faire des Post Rapides durant la phase de Surveillance<br/>


### Comment compiler ngPost
#### les dépendances:
- build-essential (compilateur C++, libstdc++, make,...)
- Qt 6.8.2 (librairies, headers, qmake et lrelease)
- libssl (v1.0.2 or v1.1) mais devrait déjà être installée sur votre système
- openvpn, wireguard-tools et wireguard-go (optionnels, utiles pour le tunnel VPN Linux et le packaging AppImage avec VPN)

#### Compilation:
- allez dans le dossier **src** ou copiez le en **bin**
- qmake
- make (-j nombre_de_threads)?

C'est tout, vous devriez avoir l'exécutable **ngPost**</br>
vous pouvez le copiez quelque part accessible dans votre PATH.<br/>
<br />
Comme ngPost est écrit en C++/Qt, vous pouvez le compiler sur tous les OS (Linux / Windows / MacOS / Android)<br/>
Les dernieres versions packagées sont disponibles ici<br/>
Une alternative pour compiler est [d'installer QT](https://www.qt.io/download) et de charger le fichier ngPost.pro dans QtCreator<br/>


### Anciennes archives v4.16

Les sections ci-dessous sont conservées pour les utilisateurs de la version
4.16. Leurs liens, dépendances et ancien chemin `~/.ngPost` ne concernent pas
les versions 5.x de ngPost ; utilisez les paquets et les chemins indiqués au début de ce fichier.

#### version Linux portable: AppImage compilée avec Qt v5.12.6, GLIBC 2.24
- téléchargez [ngPost_v4.16-x86_64.AppImage](https://github.com/Hydro74000/ngPost/releases/download/v4.16/ngPost_v4.16-x86_64.AppImage)
- chmod 755 ngPost_v4.16-x86_64.AppImage
- si vous le lancez sans paramètres, l'interface graphique s'ouvrira, sinon c'est en mode ligne de commande. (cf ngPost --help -l fr)
- pour le fichier de configuration, éditez le fichier **~/.ngPost** et copiez [ce modèle](https://raw.githubusercontent.com/Hydro74000/ngPost/master/ngPost_fr.conf) (ne pas mettre l'extension .conf!)

PS: pour des systèmes plus vieux GLIBC < 2.24, voici une version compilée sous Debian8 avec GLIBC 2.19 et Qt v5.8.0: [ngPost_v4.16-x86_64_debian8.AppImage](https://github.com/Hydro74000/ngPost/releases/download/v4.16/ngPost_v4.16-x86_64_debian8.AppImage)


#### version Raspbian portable (armhf pour Raspberry PI)
- téléchargez [ngPost_v4.16-armhf.AppImage](https://github.com/Hydro74000/ngPost/releases/download/v4.16/ngPost_v4.16-armhf.AppImage)
- chmod 755 ngPost_v4.16-armhf.AppImage
- si vous le lancez sans paramètres, l'interface graphique s'ouvrira, sinon c'est en mode ligne de commande. (cf ngPost --help -l fr)
- pour le fichier de configuration, éditez le fichier **~/.ngPost** et copiez [ce modèle](https://raw.githubusercontent.com/Hydro74000/ngPost/master/ngPost_fr.conf) (ne pas mettre l'extension .conf!)

**Comme rar n'est pas disponible sur RPI, le support de 7zip a été ajouté.** Faites pointer RAR_PATH sur 7z et si besoin (pas utile) utilisez RAR_EXTRA pour les options de 7z. Vous devriez avoir ceci:
<pre>
## RAR or 7zip absolute file path (external application)
## /!\ The file MUST EXIST and BE EXECUTABLE /!\
## this is set for Linux environment, Windows users MUST change it
#RAR_PATH = /usr/bin/rar
RAR_PATH = /usr/bin/7z

## RAR EXTRA options (the first 'a' will be added automatically)
## -hp will be added if you use a password with --gen_pass, --rar_pass or using the HMI
## -v42m will be added with --rar_size or using the HMI
## you could change the compression level, lock the archive, add redundancy...
#RAR_EXTRA = -ep1 -m0 -k -rr5p
RAR_EXTRA = -mx0 -mhe=on
</pre>

#### Windows installer
- Utilisez l'installeur [ngPost_v4.16_x64_setup.exe](https://github.com/Hydro74000/ngPost/releases/download/v4.16/ngPost_v4.16_x64_setup.exe) ou [ngPost_v4.16_x86_setup.exe](https://github.com/Hydro74000/ngPost/releases/download/v4.16/ngPost_v4.16_x86_setup.exe) pour la version 32bit
- lancez l'application **ngPost.exe**, l'interface graphique s'ouvrira. Changez tous vos paramètres dont la langue puis cliquez sur **sauver**
- vous pouvez bien sûr ensuite l'utiliser en ligne de commande. cf ngPost --help

**Know Issue with non SSL support:** you may need to install [msvc2015 redistribuables](https://www.microsoft.com/en-us/download/details.aspx?id=48145) as libssl depends on its APIs<br/>


#### MacOS release built on High Sierra (v10.13)
- téléchargez [ngPost_v4.16.dmg](https://github.com/Hydro74000/ngPost/releases/download/v4.16/ngPost_v4.16.dmg)
- si vous le lancez sans paramètres, l'interface graphique s'ouvrira, sinon c'est en mode ligne de commande. (cf ngPost --help -l fr)
- pour le fichier de configuration, éditez le fichier **~/.ngPost** et copiez [ce modèle](https://raw.githubusercontent.com/Hydro74000/ngPost/master/ngPost_fr.conf) (ne pas mettre l'extension .conf!)


### Alternatives

Voici une liste des posteurs alternatif sur le [github de Nyuu](https://github.com/animetosho/Nyuu/wiki/Usenet-Uploaders).



### Licence
**ngPost** est publié sous licence **GPL v3 **
<pre>
//========================================================================
//
// Copyright (C) 2020 Matthieu Bruel <Matthieu.Bruel@gmail.com>
// This file is a part of ngPost : https://github.com/Hydro74000/ngPost
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 3..
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <http://www.gnu.org/licenses/>
//
//========================================================================
</pre>


### Questions / Issues / Requests
n'hésitez pas à m'envoyer un mail
- si vous avez un problème pour compiler ou lancer ngPost
- si vous avez des commentaires sur le code, des questions sur l'implémentation ou des propositions d'amélioration.
- si vous avez des idées pour de nouvelles fonctionalités.
<br/>
Voici mon email: Matthieu.Bruel@gmail.com


### Supported Languages
Pour l'instant ngPost est traduit en Anglais, Allemand, Chinois, Espagnol, Français et Portugais.<br/>
Si vous shouhaitez le traduire dans une autre langue, c'est très simple (Qt fourni un GUI pour cela: QtLinguist), contactez moi pour plus d'information (Matthieu.Bruel@gmail.com)


### Thanks
- Uukrull for his intensive testing and feedbacks and for building all the MacOS packages.
- awsms for his testing on proper server with a 10Gb/s connection that helped to improve ngPost's upload speed and the multi-threading support
- animetosho for having developped ParPar, the fasted par2 generator ever!
- demanuel for the dev of NewsUP that was my first poster
- noobcoder1983 for the German translation
- tiriclote for the Spanish translation
- hunesco for the Portuguese translation
- Peng for the Chinese translation
- all ngPost users ;)


### ☕ Soutenir le projet

ngPost est un logiciel libre, gratuit et sans publicité, maintenu avec passion. Si l'application vous fait gagner du temps ou vous rend service au quotidien, vous pouvez soutenir son développement :
- [Offrez un café au développeur via PayPal](https://paypal.me/ngpost) pour encourager les futures versions et le maintien des protocoles.
- Laissez une étoile ⭐ sur le dépôt GitHub pour faire connaître le projet.
- Partagez vos retours, signalements de bugs ou suggestions d'améliorations.
