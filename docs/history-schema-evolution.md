# Évolution du schéma de l'historique

À partir du schéma v6 (ngPost 5.8), une version plus ancienne de ngPost continue de
fonctionner sur un historique écrit par une version plus récente. Revenir à une version
antérieure ne fait donc pas perdre l'historique. ngPost 5.7 et les versions antérieures
(schéma v5 et moins) refusent tout historique plus récent, et le refuseront toujours.

Le code de cette compatibilité est dans `src/history/PostHistoryStoreCompat.cpp`. Les
tests sont dans `tests/unit/tst_QueueStoreSqlite`.

## Ce que fait la v6

### Version et compatibilité

- `schema_meta('version')` est le dernier schéma qui a écrit l'historique.
- `schema_meta('compat')` est le plus ancien schéma encore autorisé à l'écrire.
- **Sans `compat`, la compatibilité vaut la version.** Une version plus récente doit
  donc l'écrire pour qu'une plus ancienne puisse ouvrir son historique.
- Une version plus ancienne refuse un `compat` supérieur à son propre schéma. Elle
  n'abaisse jamais `version` ni `compat`.
- Elle n'exécute aucun DDL sur un historique plus récent. Elle vérifie seulement que
  chaque table, colonne et index de son propre schéma y figure.

### Posts marqués

`posts.min_schema` est posé sur un post qui dépend d'un élément qu'une version plus
ancienne ne connaît pas. Ce post est laissé à la version plus récente, et avec lui
chaque post d'une file qui en contient un.

Une version plus ancienne affiche ces posts en lecture seule. Elle ne les reprend, ne
les récupère, ne les réclame, ne les balaie, ne les supprime, ne les régénère et ne les
exporte jamais.

Sur chaque connexion, des triggers TEMP refusent toute modification de leurs lignes et
de leur file. Ces triggers partent des posts marqués, via l'index `idx_posts_min_schema`.
Un historique sans post marqué ne paie presque rien pour eux.

### Lieux réservés

Une version plus ancienne ne supprime jamais un lieu tenu par un tel post
(`post_path_refs`) lors du nettoyage des sources. Elle n'y écrit pas non plus lors d'une
régénération de NZB ou d'un export de fiche depuis l'Historique.

Le chemin est contrôlé de trois façons :
- par son nom ;
- par la cible d'un lien placé à cet endroit ;
- par les lieux tenus qui le contiennent.

Un lien trouvé à l'intérieur d'un dossier nettoyé peut disparaître, mais jamais ce vers
quoi il pointe.

Le reste de ce qu'elle écrit n'est pas contrôlé, comme en v6 elle-même : NZB et
archives du moteur historique, export CSV.

## Règles pour tout changement de schéma après la v6

1. **Uniquement additif tant que `compat` ne change pas.** Ajouter des tables, des
   colonnes nullables ou avec un DEFAULT, des index. Ne jamais renommer, supprimer ou
   restreindre ce qu'un schéma plus ancien possède, ses index compris. Ne jamais changer
   le sens d'une colonne ou d'une valeur existante, ni réaffecter une valeur de CHECK.
   Garder WAL.
2. **Marquer ce qu'une version plus ancienne traiterait mal.** Cela concerne un post
   qui utilise une nouvelle colonne, un nouvel état d'une table v6 ou un nouveau type
   d'artefact. Plus largement, cela vaut pour tout ce qu'une version plus ancienne
   reprendrait, nettoierait ou publierait à tort. Poser `posts.min_schema` au nouveau
   schéma, dans la même transaction.
3. **Les nouvelles tables liées à un post utilisent `ON DELETE CASCADE`.** Une version
   plus ancienne supprime ses propres posts sans les connaître. Les lignes qu'elle écrit
   restent valides sans réconciliation.
4. **Garder le même protocole de propriété** (`OwnerLock`, `posts.owner_id`). C'est par
   lui qu'une version plus ancienne reconnaît les propriétaires vivants.
5. **Migrer sans aucune autre instance de ngPost sur l'historique**, même pour une
   migration additive.
6. **Un changement incompatible relève `compat`.** Avant de le faire :
   - relever `PostHistoryStore::kOldestReader` au même schéma : la conversion demande
     alors l'accord de l'utilisateur (voir « Conversion avec accord » plus bas) ;
   - y ajouter ce que la conversion prend de place (`historyupgrade::room()`) ;
   - annoncer dans les notes de version que les versions plus anciennes refuseront
     l'historique.
7. **Tester contre le code plus ancien.** Garder une copie figée du code d'historique
   de la plus ancienne version que `compat` admet. Rejouer sur l'historique migré son
   démarrage, ses actions de l'Historique et ses réclamations. `tst_QueueStoreSqlite`
   porte le côté v6 de ces vérifications.

## Conversion avec accord

Un historique que l'ancienne version ne saurait plus ouvrir n'est jamais converti sans
l'accord de l'utilisateur. C'est le cas du passage de la v5 (ngPost 5.7) à la v6. Un
historique sans aucun post ni article est converti sans question.

- `PostHistoryStore::initialize()` refuse un tel historique (`history_upgrade_required`).
  Aucun chemin ne peut donc le convertir sans passer par la question.
- `upgradeFacts()` dit ce qu'il contient, en lecture seule : le fichier ne change pas.
- La question vient avant toute ouverture : une fenêtre au démarrage, une question dans
  un terminal, ou `--upgrade_history backup|no_backup` là où personne ne peut répondre.
  Sans accord, ngPost se ferme et rien n'est posté.
- `upgrade()` fait tout sur une seule connexion, qui réserve l'historique
  (`locking_mode=EXCLUSIVE`) : refus si un autre programme l'a ouvert, sauvegarde par
  `VACUUM INTO`, contrôle de la sauvegarde (`quick_check`, lignes de chaque table),
  puis conversion en une transaction. Un fichier mis à la place de celui dont on a parlé
  à l'utilisateur n'est pas converti.
- La sauvegarde s'appelle `<historique>.v<schéma>-backup`. Elle n'en remplace jamais une
  autre, et ngPost ne la supprime jamais. Ni elle, ni l'historique, ni un dossier qui le contient
  ne sont pris par un scan ou une surveillance : ils portent les mots de passe.
