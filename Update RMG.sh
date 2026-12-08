echo "Updating code..."
git fetch
git reset --hard origin/master
#rm -rf ./Build
rm -f ./Bin/Release/*.exe
rm -f ./Bin/Release/*.dll
rm -f ./Bin/Release/*/*.dll
./Source/Script/Build.sh Release
