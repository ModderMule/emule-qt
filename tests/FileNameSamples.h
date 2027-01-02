#pragma once

/// @file FileNameSamples.h
/// @brief Real-life file names whose letters must survive every read and write path.

#include <QByteArray>
#include <QString>
#include <QStringList>

namespace eMule::testing {

/// Names Windows-1252 can hold: German, Spanish, French, Portuguese, Italian, Nordic, Dutch.
/// Several end an accented capital or ß before ’ – … ™ ®: valid UTF-8 by accident.
inline QStringList westernFileNames()
{
    return {
        QStringLiteral("Die Ärzte – Männer sind Schweine.mp3"),
        QStringLiteral("Über den Dächern – Größe & Maß (Österreich).avi"),
        QStringLiteral("Groß–Klein.avi"),
        QStringLiteral("Strauß’ Walzer.mp3"),
        QStringLiteral("MENÜ…final.pdf"),
        QStringLiteral("Spaß… am „Abend“.avi"),
        QStringLiteral("El Niño – ¿Dónde está el Señor Muñoz.avi"),
        QStringLiteral("¡Ándale! Canción del corazón, pingüino.mp3"),
        QStringLiteral("ESPAÑA–FRANCIA 1ª parte.mkv"),
        QStringLiteral("Ñ°1 Ñ°2.avi"),
        QStringLiteral("BEYONCÉ’S Best.mp3"),
        QStringLiteral("CAFÉ® ROSÉ©.mp3"),
        QStringLiteral("CAFÉ™.mp3"),
        QStringLiteral("Le Cœur à l’œuvre – Noël.mkv"),
        QStringLiteral("São João – Não há coração.mp3"),
        QStringLiteral("La città è più bella, perché sì.avi"),
        QStringLiteral("Blåbærgrød på Ærø – Ø.flac"),
        QStringLiteral("Šakal Žižek 50€.txt"),
    };
}

/// Names only Unicode can hold.
inline QStringList unicodeFileNames()
{
    return {
        // Korean, composed and as macOS splits it
        QStringLiteral("기생충 – 한국 영화 (2019).mkv"),
        QStringLiteral("방탄소년단 - 봄날.mp3"),
        QStringLiteral("한글 파일.avi").normalized(QString::NormalizationForm_D),
        // Chinese, simplified, traditional, and beyond the BMP
        QStringLiteral("卧虎藏龙【国语中字】.mkv"),
        QStringLiteral("臥虎藏龍 – 繁體中文字幕.avi"),
        QStringLiteral("周杰倫 - 青花瓷(官方版).mp3"),
        QStringLiteral("𠮷野家𠀀.txt"),
        // Thai, with vowel and tone marks
        QStringLiteral("ต้มยำกุ้ง พากย์ไทย.avi"),
        QStringLiteral("เพลงไทย – รักเธอที่สุด.mp3"),
        QStringLiteral("ผู้หญิงที่น้ำตก ๒๕๖๐.mkv"),
        // others
        QStringLiteral("千と千尋の神隠し.mkv"),
        QStringLiteral("Москва слезам не верит.avi"),
        QStringLiteral("Ζορμπάς – Ελλάδα.mp3"),
        QStringLiteral("Zażółć gęślą jaźń.txt"),
        QStringLiteral("שלום – مرحبا.mp3"),
        QStringLiteral("Männer.mp3").normalized(QString::NormalizationForm_D),
        // looks like damage, is a name on disk: must stay
        QStringLiteral("Ã© la.mp3"),
    };
}

/// Names in the codepage of an old client. Not readable without knowing it, but the bytes
/// must go back to that client as they came (browsing its folders).
inline QList<QByteArray> legacyCodepageNames()
{
    return {
        QByteArray::fromHex("b1e2bbfdc3e620c7d1b1b920bfb5c8ad"),   // cp949 기생충 한국 영화
        QByteArray::fromHex("ced4bba2b2d8c1fa20b9fad3efd6d0d7d6"),   // gbk 卧虎藏龙 国语中字
        QByteArray::fromHex("aad7aaeac2c3c07320c163c5e9a4a4a4e5"),   // big5 臥虎藏龍 繁體中文
        QByteArray::fromHex("b5e9c1c2d3a1d8e9a720bed2a1c2ece4b7c2"),   // cp874 ต้มยำกุ้ง พากย์ไทย
        QByteArray::fromHex("90e782c690e7907182cc905f894282b5"),   // cp932 千と千尋の神隠し
    };
}

} // namespace eMule::testing
