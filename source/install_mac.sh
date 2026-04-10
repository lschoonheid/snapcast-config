if command -v brew &>/dev/null; then
    brew bundle --file=./Brewfile 
else
    echo "⚠️  Homebrew is not installed. Please install Homebrew first: https://brew.sh/"
    exit 1
fi

make install