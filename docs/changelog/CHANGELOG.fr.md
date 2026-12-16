# Notes de version (français)

Les trois dernières versions de `CHANGELOG.md`, traduites : l'écran d'accueil
les affiche dans cette langue. Les titres (`## version - date`) restent comme
dans `CHANGELOG.md` : ce sont eux qui relient une version à sa traduction. Une
version absente de ce fichier s'affiche en anglais.

## 0.15.5 - 2026-12-16

- Correction des contours et ombres des personnages passant devant les visages et les corps avec le moteur de rendu natif.

## 0.15.4 - 2026-12-07

- Correction d'un blocage/crash après de longues sessions ou cinématiques causé par le débordement des piles de callbacks EE dans le tas du jeu (y compris depuis les sauvegardes rapides existantes).

## 0.15.3 - 2026-12-06

- Correction des bâtiments et décors distants visibles à travers les murs avec le moteur de rendu natif.

## 0.15.2 - 2026-12-06

- Correction de certains ennemis et objets composites devenant invisibles avec le moteur de rendu natif.

## 0.15.1 - 2026-12-06

- Correction des images dédoublées dans les cinématiques en temps réel avec le moteur de rendu natif.

## 0.15.0 - 2026-12-06

- Ajout des sauvegardes automatiques sur un emplacement dédié en lecture seule (toutes les 2 minutes par défaut, avec activation, intervalle et type de notification configurables dans F1 > Sauvegardes).

## 0.14.2 - 2026-11-28

- Correction d'une fuite mémoire IOP sur les longues sessions qui pouvait bloquer le jeu au lancement d'une cinématique.
- Correction de l'étoile d'objectif qui ne s'affichait pas sur la carte complète.

## 0.14.1 - 2026-11-27

- Avec « Sauter les animations de sorts » activé, les effets visuels et sons en combat des sorts comme Épée de foudre se chargent et se jouent à nouveau normalement.
- Avec la limite d'objets à 999 activée, les deux-points de l'horloge du temps de jeu s'affichent correctement au lieu de `11`.

## 0.13.0 - 2026-11-26

- Nouveau « Mode Remaster » (activé par défaut) : upscaling GPU 2x des textures (Anime4K CNN pour la 3D et 2xBR pour la 2D/interface), mipmaps, filtrage anisotrope 16x, SSAO demi-résolution, FXAA et netteté adaptative (CAS).
- Optimisations majeures des performances et de la consommation sur Steam Deck : génération directe des contours et volumes d'ombres VU1, skinning et culling 3D SIMD (SSE/AVX2), fusion des draw calls, compilation Zen 2 + ThinLTO et réduction de la charge au repos.
- Menu Affichage allégé : suppression des options obsolètes « Filtre de mise à l'échelle » et « Image plus nette ».

## 0.12.7 - 2026-11-25

- 60 ips plus stables, consommation et chauffe réduites sur Steam Deck en exploration comme en combat.

## 0.12.6 - 2026-11-23

- Nouvelle option « Sauter les animations de sorts » : la scène d'un sort ou d'une technique spéciale est passée toute seule, sans bouton à presser.

## 0.12.5 - 2026-11-23

- L'écran des succès affiche la progression d'un succès à compteur (par exemple 3/9 transporteurs) tant qu'il est en cours.
- La barre de défilement de la liste de sorts en combat reste dans sa fenêtre quand la liste est courte.

## 0.12.4 - 2026-11-23

- L'option de limite d'objets va maintenant jusqu'à 999 par objet au lieu de 99.
- Nouvelle option « Voyage rapide depuis la carte » : carte ouverte, choisissez un transporteur activé avec la croix directionnelle et voyagez-y.

## 0.12.3 - 2026-11-22

- La notification RetroAchievements ne s'affiche plus à chaque lancement du jeu.
- Les notifications de succès débloqué, de caméra libre, de sac plein et de sauvegarde rapide sont traduites en français, allemand, espagnol et italien.
- Le halo autour d'un personnage (l'aura de l'Épée de foudre) redevient un fin contour blanc, plus une large traînée de lumière sur le sol.
- Le nom de la zone en bas de l'écran s'affiche en entier en français, allemand, espagnol et italien (les accents sont dessinés en lettres simples) ; il était coupé au premier accent ou tiret, ou absent.

## 0.12.2 - 2026-11-22

- Le saut arrière en combat n'est plus beaucoup trop haut et trop long à 60 images par seconde.

## 0.12.1 - 2026-11-22

- L'import d'une sauvegarde PCSX2 ne laisse plus une sauvegarde vide (le jeu la disait corrompue) avec certaines cartes mémoire ; refaire l'import depuis l'installeur la répare.
- Avec un disque européen, le texte du jeu démarre dans la langue de la Deck (celle de Steam, sinon du système) au premier lancement, comme l'installeur et le menu ; en anglais si cette langue n'est pas parmi les cinq.
- Les monstres chiens de pierre ont leurs textures (ils étaient gris et transparents).
- Charger un état sauvegardé ne fige ni ne plante plus le jeu, et ne casse plus le menu pause, avec les textes européens.

## 0.12.0 - 2026-11-22

- L'installeur peut importer votre sauvegarde PCSX2 du jeu : il cherche seul votre carte mémoire (PCSX2, EmuDeck, RetroDECK, carte SD), et vous pouvez choisir un fichier ou un dossier à la main s'il n'en trouve pas.
- Les logos au démarrage se passent avec un bouton (A, B, X, Y ou Start), aussi au premier lancement.
- Le « Appuyez sur A » de l'écran de chargement apparaît dès que le jeu est chargé, pas après tout le texte de l'histoire.
- L'écran d'accueil fait de petits sons : un léger tic quand la sélection bouge, un tap quand on appuie sur un bouton, un accord chaleureux quand Jouer lance le jeu.
- Une nouvelle partie commence avec la rotation de la caméra sur « Inversée » ; les sauvegardes existantes gardent leur choix.
- Plus de combinaisons de boutons : L4 (F1) ouvre le menu. Outils de développeur supprimés.
- Rendu natif, plus léger sur le Deck : 60 ips stables, environ 4 W de moins. Démarre en 2x. Les packs de textures ne sont pas dessinés pour l'instant.
- Plus d'option « Plein écran » ni de F11 : le jeu est toujours en plein écran sur le Deck.
- Les chargements rapides gardent la musique, les combats et les textures, même après avoir redémarré le jeu.
- Les chargements rapides faits pendant l'affichage des récompenses de combat ne perdent plus les textures du décor (faites une nouvelle sauvegarde rapide : les anciennes gardent le problème).
- Continuer charge votre dernière sauvegarde rapide, pas l'endroit où vous avez laissé le jeu.
- Écraser une sauvegarde rapide : la question commence sur Écraser, pas sur Annuler.

## 0.11.0 - 2026-11-19

- Continuer : l'écran d'accueil reprend là où vous avez laissé le jeu.
- États de sauvegarde : 5 emplacements, F2 pour sauvegarder, F3 pour charger (voir `docs/SAVESTATES.md`).
- Boutons arrière réglés à l'ajout à Steam : L4 menu, L5 pause, R4 sauvegarde, R5 chargement.
- Astuces illustrées dans l'installeur pendant la compilation.
- Transition de chargement après Jouer.
- Écran d'accueil et réglages redessinés ; la mise à jour est dans « Nouveautés ».
- Le menu est une seule fenêtre centrée, avec les pages États de sauvegarde, Actions et Aide.
- La pause est sur F5 (elle était sur F2).
- Le jeu se met en pause quand sa fenêtre perd le focus (nouveau défaut).
